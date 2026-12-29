#include "pico/stdlib.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "hardware/structs/ioqspi.h"
#include "hardware/structs/sio.h"
#include "hardware/pio.h"
#include "ws2812.pio.h"
#include "tusb.h"
#include <string.h>

// ============================================================================
// PARAMETRES UTILISATEUR (A CONFIGURER SELON VOS BESOINS)
// ============================================================================

// Broches SWD sur le RP2040-Zero
#define SWCLK_PIN               2
#define SWDIO_PIN               3
#define WS2812_PIN              16  // LED RGB intégrée au RP2040-Zero

// Vitesse de l'horloge SWD en kHz (250 kHz validé avec CJMCU-0108)
#define SWD_CLOCK_KHZ           250

// Période d'échantillonnage en millisecondes (10 ms = 100 Hz)
#define SAMPLE_PERIOD_MS        10

// Adresses RAM fixes dans le XMC1302   
#define XMC_ARRAY_ADDR          0x20003F00  // Adresse de départ de la structure
#define XMC_ARRAY_WORD_COUNT    12          // 12 mots de 32 bits = 48 octets
#define XMC_VAR1_ADDR           0           // Désactivé
#define XMC_VAR2_ADDR           0           // Désactivé

// Nombre maximum de relectures immédiates si seq est impair (écriture TSDZ8 en cours)
#define MAX_SEQLOCK_RETRIES     5

// Nombre d'échecs SWD consécutifs avant de considérer le vélo éteint et vider la page Flash
// 25 * 10 ms = 250 ms de perte totale avant flush_partial_page_to_flash()
#define SWD_LOSS_FLUSH_TICKS    25

// Taille de Flash allouée aux logs (DOIT être un multiple de 4096 octets)
#define FLASH_LOG_ALLOC_SIZE    (1536 * 1024)

// ============================================================================

#define ACTIVE_ARRAY_WORDS ((XMC_ARRAY_ADDR != 0) ? XMC_ARRAY_WORD_COUNT : 0)
#define EXTRA_WORDS        ((XMC_VAR1_ADDR != 0 ? 1 : 0) + (XMC_VAR2_ADDR != 0 ? 1 : 0))
#define SAMPLE_WORDS       (ACTIVE_ARRAY_WORDS + EXTRA_WORDS)
#define SAMPLE_BYTES       (SAMPLE_WORDS * 4)

static_assert(SAMPLE_WORDS > 0, "Au moins une adresse SWD doit etre activee !");
static_assert((FLASH_LOG_ALLOC_SIZE % FLASH_SECTOR_SIZE) == 0, "FLASH_LOG_ALLOC_SIZE doit etre un multiple de 4096 !");

// Bloc d'alignement = plus petit multiple commun de SAMPLE_BYTES et d'une page (256),
// calcule a la compilation (48 octets -> 768). Chaque bloc commence sur un echantillon.
// L'ecriture en Flash reste faite page par page (256 octets).
static constexpr uint32_t pgcd(uint32_t a, uint32_t b) { return b ? pgcd(b, a % b) : a; }
static constexpr uint32_t LOG_BLOCK_SIZE  = SAMPLE_BYTES / pgcd(SAMPLE_BYTES, FLASH_PAGE_SIZE) * FLASH_PAGE_SIZE;
// Zone utilisable : nombre entier de blocs
static constexpr uint32_t LOG_USABLE_SIZE = (FLASH_LOG_ALLOC_SIZE / LOG_BLOCK_SIZE) * LOG_BLOCK_SIZE;

#define PICO_TOTAL_FLASH_SIZE   (2 * 1024 * 1024)
uint32_t g_flash_log_offset   = PICO_TOTAL_FLASH_SIZE - FLASH_LOG_ALLOC_SIZE;
uint32_t g_flash_log_max_size = FLASH_LOG_ALLOC_SIZE;

// Variables globales partagées avec msc_disk.c
volatile uint32_t g_logged_bytes = 0;
volatile bool g_usb_mounted      = false;

// Tampon RAM d'une page Flash (256 octets)
static uint8_t page_buffer[FLASH_PAGE_SIZE];
static uint32_t page_buf_idx = 0;

// --- Pilotage LED RGB WS2812 (RP2040-Zero) ---
static inline void set_rgb_led(uint8_t r, uint8_t g, uint8_t b) {
    uint32_t grb = ((uint32_t)g << 16) | ((uint32_t)r << 8) | (uint32_t)b;
    pio_sm_put_blocking(pio0, 0, grb << 8u);
}

// --- Lecture du bouton BOOTSEL (Exécuté en RAM pour sécurité Flash) ---
bool __no_inline_not_in_flash_func(get_bootsel_button)(void) {
    const uint CS_PIN_INDEX = 1;
    uint32_t flags = save_and_disable_interrupts();

    hw_write_masked(&ioqspi_hw->io[CS_PIN_INDEX].ctrl,
                    GPIO_OVERRIDE_LOW << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                    IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);

    for (volatile int i = 0; i < 1000; ++i);
    bool button_state = !(sio_hw->gpio_hi_in & (1u << CS_PIN_INDEX));

    hw_write_masked(&ioqspi_hw->io[CS_PIN_INDEX].ctrl,
                    GPIO_OVERRIDE_NORMAL << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                    IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);

    restore_interrupts(flags);
    return button_state;
}

// --- Opérations Flash sécurisées (Exécutées en RAM) ---
void __no_inline_not_in_flash_func(flash_write_page_safe)(uint32_t offset, const uint8_t* data) {
    uint32_t ints = save_and_disable_interrupts();
    flash_range_program(offset, data, FLASH_PAGE_SIZE);
    restore_interrupts(ints);
}

void __no_inline_not_in_flash_func(flash_erase_all_logs)(void) {
    uint32_t ints = save_and_disable_interrupts();
    flash_range_erase(g_flash_log_offset, g_flash_log_max_size);
    restore_interrupts(ints);
    g_logged_bytes = 0;
    page_buf_idx = 0;
}

uint32_t scan_existing_log_size(void) {
    const uint8_t* base = (const uint8_t*)(XIP_BASE + g_flash_log_offset);
    for (uint32_t offset = 0; offset < LOG_USABLE_SIZE; offset += LOG_BLOCK_SIZE) {
        bool is_erased = true;
        for (uint32_t i = 0; i < LOG_BLOCK_SIZE; i++) {
            if (base[offset + i] != 0xFF) {
                is_erased = false;
                break;
            }
        }
        if (is_erased) return offset;
    }
    return LOG_USABLE_SIZE;
}

bool append_sample_to_flash(const uint8_t* sample_data, uint32_t len) {
    uint32_t src_offset = 0;
    bool page_written = false;

    while (src_offset < len) {
        uint32_t space_left = FLASH_PAGE_SIZE - page_buf_idx;
        uint32_t chunk = (len - src_offset < space_left) ? (len - src_offset) : space_left;

        memcpy(&page_buffer[page_buf_idx], &sample_data[src_offset], chunk);
        page_buf_idx += chunk;
        src_offset += chunk;

        if (page_buf_idx == FLASH_PAGE_SIZE) {
            if ((g_logged_bytes + FLASH_PAGE_SIZE) <= LOG_USABLE_SIZE) {
                flash_write_page_safe(g_flash_log_offset + g_logged_bytes, page_buffer);
                g_logged_bytes += FLASH_PAGE_SIZE;
                page_written = true;
            }
            page_buf_idx = 0;
        }
    }
    return page_written;
}

void flush_partial_page_to_flash(void) {
    if (page_buf_idx > 0 && (g_logged_bytes + FLASH_PAGE_SIZE) <= LOG_USABLE_SIZE) {
        memset(&page_buffer[page_buf_idx], 0xFF, FLASH_PAGE_SIZE - page_buf_idx);
        flash_write_page_safe(g_flash_log_offset + g_logged_bytes, page_buffer);
        g_logged_bytes += FLASH_PAGE_SIZE;
        page_buf_idx = 0;
        // Saute au bloc suivant (les pages sautees restent effacees, donc a 0xFF)
        g_logged_bytes = (g_logged_bytes + LOG_BLOCK_SIZE - 1) / LOG_BLOCK_SIZE * LOG_BLOCK_SIZE;
    }
}

// --- Pilote SWD (ARM ADIv5) ---
static uint32_t swd_half_period_us = 2;

static inline void swd_delay(void) {
    if (swd_half_period_us > 0) busy_wait_us_32(swd_half_period_us);
}

static inline void swd_write_bit(uint8_t bit) {
    gpio_put(SWDIO_PIN, bit & 1);
    swd_delay();
    gpio_put(SWCLK_PIN, 1);
    swd_delay();
    gpio_put(SWCLK_PIN, 0);
}

static inline uint8_t swd_read_bit(void) {
    swd_delay();
    gpio_put(SWCLK_PIN, 1);
    uint8_t bit = gpio_get(SWDIO_PIN);
    swd_delay();
    gpio_put(SWCLK_PIN, 0);
    return bit;
}

static void swd_turnaround_to_read(void) {
    gpio_put(SWDIO_PIN, 1);
    gpio_set_dir(SWDIO_PIN, GPIO_IN);
    swd_delay();
    gpio_put(SWCLK_PIN, 1);
    swd_delay();
    gpio_put(SWCLK_PIN, 0);
}

static void swd_turnaround_to_write(void) {
    swd_delay();
    gpio_put(SWCLK_PIN, 1);
    swd_delay();
    gpio_put(SWCLK_PIN, 0);
    gpio_set_dir(SWDIO_PIN, GPIO_OUT);
}

static void swd_line_reset(void) {
    gpio_set_dir(SWDIO_PIN, GPIO_OUT);
    gpio_put(SWDIO_PIN, 1);
    for (int i = 0; i < 55; i++) swd_write_bit(1);
}

uint8_t swd_transfer(uint8_t ap_ndp, uint8_t r_nw, uint8_t addr, uint32_t *data) {
    uint8_t a2 = (addr >> 0) & 1;
    uint8_t a3 = (addr >> 1) & 1;
    uint8_t parity = (ap_ndp ^ r_nw ^ a2 ^ a3) & 1;

    gpio_set_dir(SWDIO_PIN, GPIO_OUT);
    swd_write_bit(1);
    swd_write_bit(ap_ndp);
    swd_write_bit(r_nw);
    swd_write_bit(a2);
    swd_write_bit(a3);
    swd_write_bit(parity);
    swd_write_bit(0);
    swd_write_bit(1);

    swd_turnaround_to_read();
    uint8_t ack = (swd_read_bit() << 0) | (swd_read_bit() << 1) | (swd_read_bit() << 2);
    if (ack != 1) {
        swd_turnaround_to_write();
        return ack;
    }

    if (r_nw) {
        uint32_t val = 0;
        uint8_t calc_p = 0;
        for (int i = 0; i < 32; i++) {
            uint8_t b = swd_read_bit();
            val |= ((uint32_t)b << i);
            calc_p ^= b;
        }
        uint8_t recv_p = swd_read_bit();
        swd_turnaround_to_write();
        swd_write_bit(0); swd_write_bit(0);
        if (calc_p != recv_p) return 0xFF;
        *data = val;
    } else {
        swd_turnaround_to_write();
        uint32_t val = *data;
        uint8_t calc_p = 0;
        for (int i = 0; i < 32; i++) {
            uint8_t b = (val >> i) & 1;
            swd_write_bit(b);
            calc_p ^= b;
        }
        swd_write_bit(calc_p);
        swd_write_bit(0); swd_write_bit(0);
    }
    return ack;
}

uint8_t swd_transfer_retry(uint8_t ap_ndp, uint8_t r_nw, uint8_t addr, uint32_t *data) {
    uint8_t ack = 0;
    for (int retry = 0; retry < 20; retry++) {
        ack = swd_transfer(ap_ndp, r_nw, addr, data);
        if (ack == 1) return 1;
        if (ack != 2) return ack;
        busy_wait_us_32(10);
    }
    return ack;
}

bool xmc_swd_init(void) {
    swd_half_period_us = (SWD_CLOCK_KHZ > 0) ? (500 / SWD_CLOCK_KHZ) : 1;

    gpio_init(SWCLK_PIN);
    gpio_init(SWDIO_PIN);
    gpio_set_dir(SWCLK_PIN, GPIO_OUT);
    gpio_put(SWCLK_PIN, 0);
    gpio_disable_pulls(SWDIO_PIN);

    swd_line_reset();
    uint16_t magic = 0xE79E;
    for (int i = 0; i < 16; i++) swd_write_bit((magic >> i) & 1);
    swd_line_reset();
    swd_write_bit(0); swd_write_bit(0);

    uint32_t dpidr = 0;
    if (swd_transfer_retry(0, 1, 0, &dpidr) != 1) return false;
    if (dpidr == 0 || dpidr == 0xFFFFFFFF) return false;

    uint32_t abort_val = 0x0000001E;
    if (swd_transfer_retry(0, 0, 0, &abort_val) != 1) return false;

    uint32_t select_val = 0x00000000;
    if (swd_transfer_retry(0, 0, 2, &select_val) != 1) return false;

    uint32_t ctrl_stat = (1u << 30) | (1u << 28);
    if (swd_transfer_retry(0, 0, 1, &ctrl_stat) != 1) return false;

    uint32_t status = 0;
    bool powered = false;
    for (int i = 0; i < 50; i++) {
        if (swd_transfer_retry(0, 1, 1, &status) == 1) {
            if ((status & ((1u << 31) | (1u << 29))) == ((1u << 31) | (1u << 29))) {
                powered = true;
                break;
            }
        }
        sleep_ms(1);
    }
    if (!powered) return false;

    select_val = 0x00000000;
    if (swd_transfer_retry(0, 0, 2, &select_val) != 1) return false;

    uint32_t csw = 0x23000012;
    if (swd_transfer_retry(1, 0, 0, &csw) != 1) return false;

    return true;
}

// Lit count mots de 32 bits sans jamais risquer de glissement du pipeline SWD
bool xmc_read_words(uint32_t addr, uint32_t *buf, size_t count) {
    // 1. Ecrit l'adresse de départ dans AP TAR (addr = 1)
    if (swd_transfer_retry(1, 0, 1, &addr) != 1) return false;

    // 2. Lance la 1ère lecture pipelined AP DRW (addr = 3, dummy)
    uint32_t dummy = 0;
    if (swd_transfer(1, 1, 3, &dummy) != 1) return false;

    // 3. Lit les (count - 1) premiers mots en rafale
    // Si un WAIT (ack=2) ou un parasite survient sur AP DRW, on rejette immédiatement
    // la rafale pour éviter tout décalage du pointeur TAR auto-incrémenté.
    for (size_t i = 0; i < count - 1; i++) {
        if (swd_transfer(1, 1, 3, &buf[i]) != 1) {
            return false;
        }
    }

    // 4. Récupère le dernier mot dans DP RDBUFF (ap_ndp = 0, addr = 3)
    if (swd_transfer_retry(0, 1, 3, &buf[count - 1]) != 1) return false;

    return true;
}

/*
//bool xmc_read_words(uint32_t addr, uint32_t *buf, size_t count) {
    if (swd_transfer_retry(1, 0, 1, &addr) != 1) return false;

    uint32_t dummy = 0;
    if (swd_transfer_retry(1, 1, 3, &dummy) != 1) return false;

    for (size_t i = 0; i < count - 1; i++) {
        if (swd_transfer_retry(1, 1, 3, &buf[i]) != 1) return false;
    }

    if (swd_transfer_retry(0, 1, 3, &buf[count - 1]) != 1) return false;

    return true;
}
*/

// --- Boucle principale ---
int main() {
    uint offset = pio_add_program(pio0, &ws2812_program);
    ws2812_program_init(pio0, 0, offset, WS2812_PIN, 800000);
    set_rgb_led(0, 0, 20); // Bleu au démarrage

    tusb_init();
    g_logged_bytes = scan_existing_log_size();

    bool swd_connected = xmc_swd_init();
    absolute_time_t next_sample_time = make_timeout_time_ms(SAMPLE_PERIOD_MS);
    uint32_t bootsel_hold_ms = 0;
    uint32_t blink_counter = 0;
    uint32_t fail_streak = 0;
    bool led_toggle = false;

    uint32_t last_seq = 0xFFFFFFFF;
    bool has_last_seq = false;

    while (true) {
        tud_task();

        // Gestion bouton BOOTSEL (appui long 2s = effacement Flash)
        if (get_bootsel_button()) {
            sleep_ms(10);
            bootsel_hold_ms += 10;
            if (bootsel_hold_ms >= 2000) {
                set_rgb_led(30, 0, 30);
                flash_erase_all_logs();
                has_last_seq = false;
                fail_streak = 0;
                for (int i = 0; i < 6; i++) {
                    set_rgb_led((i % 2) ? 30 : 0, 0, (i % 2) ? 30 : 0);
                    sleep_ms(80);
                }
                set_rgb_led(0, 0, 0);
                bootsel_hold_ms = 0;
            }
        } else {
            bootsel_hold_ms = 0;
        }

        // Échantillonnage SWD périodique
        if (time_reached(next_sample_time)) {
            next_sample_time = delayed_by_ms(next_sample_time, SAMPLE_PERIOD_MS);

            if ((g_logged_bytes + page_buf_idx + SAMPLE_BYTES) <= LOG_USABLE_SIZE) {
                if (!swd_connected) {
                    swd_connected = xmc_swd_init();
                    if (swd_connected) {
                        set_rgb_led(0, 25, 0);
                    } else {
                        // Si la perte de connexion dure plus de SWD_LOSS_FLUSH_TICKS (250 ms),
                        // alors seulement on considère le vélo éteint et on vide le tampon partiel
                        if (fail_streak < SWD_LOSS_FLUSH_TICKS) {
                            fail_streak++;
                            if (fail_streak >= SWD_LOSS_FLUSH_TICKS) {
                                flush_partial_page_to_flash();
                                has_last_seq = false;
                            }
                        }
                        uint32_t ticks_per_250ms = (SAMPLE_PERIOD_MS < 250) ? (250 / SAMPLE_PERIOD_MS) : 1;
                        if (++blink_counter >= ticks_per_250ms) {
                            blink_counter = 0;
                            led_toggle = !led_toggle;
                            set_rgb_led(0, 0, led_toggle ? 20 : 0);
                        }
                    }
                }
                if (swd_connected) {
                    uint32_t sample[SAMPLE_WORDS];
                    uint32_t seq_confirm = 0;
                    bool swd_ok = true;
                    bool frame_consistent = false;

                    for (uint32_t attempt = 0; attempt < MAX_SEQLOCK_RETRIES; attempt++) {
                        size_t idx = 0;
                        swd_ok = true;

                        if (ACTIVE_ARRAY_WORDS > 0) {
                            swd_ok &= xmc_read_words(XMC_ARRAY_ADDR, &sample[idx], ACTIVE_ARRAY_WORDS);
                            idx += ACTIVE_ARRAY_WORDS;
                        }
                        if (XMC_VAR1_ADDR != 0) {
                            swd_ok &= xmc_read_words(XMC_VAR1_ADDR, &sample[idx++], 1);
                        }
                        if (XMC_VAR2_ADDR != 0) {
                            swd_ok &= xmc_read_words(XMC_VAR2_ADDR, &sample[idx++], 1);
                        }

                        if (!swd_ok) {
                            break;
                        }

                        // Vérifie que seq est pair, non nul, et relit seq pour confirmer l'absence de décalage/collision
                        if ((sample[0] != 0u) && ((sample[0] & 1u) == 0u)) {
                            if (!xmc_read_words(XMC_ARRAY_ADDR, &seq_confirm, 1)) {
                                swd_ok = false;
                                break;
                            }
                            if (seq_confirm == sample[0]) {
                                frame_consistent = true;
                                break;
                            }
                        }
                    }

                    if (!swd_ok) {
                        // En cas d'erreur SWD, envoie un line reset léger pour nettoyer tout état bloqué
                        swd_connected = false;
                        blink_counter = 0;
                    } else {
                        fail_streak = 0;

                        if (frame_consistent) {
                            uint32_t current_seq = sample[0];

                            // Garde-fou : ignore toute valeur aberrante de seq (ex. > +4000 d'un coup)
                            bool seq_plausible = (!has_last_seq)
                                              || ((current_seq > last_seq) && ((current_seq - last_seq) <= 4000u))
                                              || ((current_seq < last_seq) && (current_seq <= 200u));

                            if (seq_plausible && (!has_last_seq || (current_seq != last_seq))) {
                                last_seq = current_seq;
                                has_last_seq = true;

                                bool page_flushed = append_sample_to_flash((const uint8_t*)sample, SAMPLE_BYTES);
                                if (page_flushed) {
                                    led_toggle = !led_toggle;
                                    set_rgb_led(0, led_toggle ? 25 : 0, 0);
                                }
                            }
                        }
                    }
                }

                /*
                if (swd_connected) {
                    uint32_t sample[SAMPLE_WORDS];
                    bool swd_ok = true;
                    bool frame_consistent = false;

                    for (uint32_t attempt = 0; attempt < MAX_SEQLOCK_RETRIES; attempt++) {
                        size_t idx = 0;
                        swd_ok = true;

                        if (ACTIVE_ARRAY_WORDS > 0) {
                            swd_ok &= xmc_read_words(XMC_ARRAY_ADDR, &sample[idx], ACTIVE_ARRAY_WORDS);
                            idx += ACTIVE_ARRAY_WORDS;
                        }
                        if (XMC_VAR1_ADDR != 0) {
                            swd_ok &= xmc_read_words(XMC_VAR1_ADDR, &sample[idx++], 1);
                        }
                        if (XMC_VAR2_ADDR != 0) {
                            swd_ok &= xmc_read_words(XMC_VAR2_ADDR, &sample[idx++], 1);
                        }

                        if (!swd_ok) {
                            break;
                        }

                        if ((sample[0] & 1u) == 0) {
                            frame_consistent = true;
                            break;
                        }
                    }

                    if (!swd_ok) {
                        // Simple micro-coupure SWD : on demande une réinit SWD au tick suivant
                        // SANS vider la page Flash (on ne vide qu'après SWD_LOSS_FLUSH_TICKS échecs)
                        swd_connected = false;
                        blink_counter = 0;
                    } else {
                        fail_streak = 0; // Communication validée : remet le compteur d'échecs à 0

                        if (frame_consistent) {
                            uint32_t current_seq = sample[0];

                            // N'écrit en Flash que si le numéro de séquence est nouveau
                            if (!has_last_seq || (current_seq != last_seq)) {
                                last_seq = current_seq;
                                has_last_seq = true;

                                bool page_flushed = append_sample_to_flash((const uint8_t*)sample, SAMPLE_BYTES);
                                if (page_flushed) {
                                    led_toggle = !led_toggle;
                                    set_rgb_led(0, led_toggle ? 25 : 0, 0);
                                }
                            }
                        }
                    }
                }
                */
            } else {
                flush_partial_page_to_flash();
                set_rgb_led(30, 0, 0);
            }
        }
    }
}