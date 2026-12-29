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

// Période d'échantillonnage en millisecondes (5 ms = 200 Hz)
#define SAMPLE_PERIOD_MS        5

// Adresses RAM fixes dans le XMC1302   
#define XMC_ARRAY_ADDR          0x20003F00  // Adresse de départ de la structure
#define XMC_ARRAY_WORD_COUNT    12          // 12 mots de 32 bits = 48 octets
#define XMC_VAR1_ADDR           0           // Désactivé
#define XMC_VAR2_ADDR           0           // Désactivé

// Nombre maximum de relectures immédiates si seq est impair (écriture TSDZ8 en cours)
#define MAX_SEQLOCK_RETRIES     5

// Taille de Flash allouée aux logs (DOIT être un multiple de 4096 octets)
#define FLASH_LOG_ALLOC_SIZE    (1536 * 1024)

// ============================================================================

#define ACTIVE_ARRAY_WORDS ((XMC_ARRAY_ADDR != 0) ? XMC_ARRAY_WORD_COUNT : 0)
#define EXTRA_WORDS        ((XMC_VAR1_ADDR != 0 ? 1 : 0) + (XMC_VAR2_ADDR != 0 ? 1 : 0))
#define SAMPLE_WORDS       (ACTIVE_ARRAY_WORDS + EXTRA_WORDS)
#define SAMPLE_BYTES       (SAMPLE_WORDS * 4)

static_assert(SAMPLE_WORDS > 0, "Au moins une adresse SWD doit etre activee !");
static_assert(SAMPLE_BYTES <= 255, "La taille de trame doit tenir sur 1 octet !");
static_assert((FLASH_LOG_ALLOC_SIZE % FLASH_SECTOR_SIZE) == 0, "FLASH_LOG_ALLOC_SIZE doit etre un multiple de 4096 !");

// Zone utilisable : alignée sur des pages Flash de 256 octets
static constexpr uint32_t LOG_USABLE_SIZE = (FLASH_LOG_ALLOC_SIZE / FLASH_PAGE_SIZE) * FLASH_PAGE_SIZE;

#define PICO_TOTAL_FLASH_SIZE   (2 * 1024 * 1024)
uint32_t g_flash_log_offset   = PICO_TOTAL_FLASH_SIZE - FLASH_LOG_ALLOC_SIZE;
uint32_t g_flash_log_max_size = FLASH_LOG_ALLOC_SIZE;

// Variables globales partagées avec msc_disk.c
volatile uint32_t g_logged_bytes = 0;
volatile bool g_usb_mounted      = false;

// Format d'une page Flash (256 octets), identique dans log_viewer.html :
//   [0] magic  [1] taille d'une trame  [2] position (dans les données) de la première
//   trame qui commence dans la page, 0xFF si aucune  [3] n° de démarrage
//   [4..253] 250 octets de données  [254..255] CRC16-CCITT des octets 0..253
#define PAGE_MAGIC        0xA5
#define PAGE_HEADER_SIZE  4
#define PAGE_DATA_SIZE    (FLASH_PAGE_SIZE - PAGE_HEADER_SIZE - 2)
#define NO_FRAME_START    0xFF

static uint8_t page_buffer[FLASH_PAGE_SIZE];
static uint32_t page_fill = 0;                  // Octets de données dans page_buffer
static uint8_t page_first_frame = NO_FRAME_START;
static uint8_t g_boot_id = 0;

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

void __no_inline_not_in_flash_func(flash_erase_safe)(uint32_t offset, uint32_t len) {
    uint32_t ints = save_and_disable_interrupts();
    flash_range_erase(offset, len);
    restore_interrupts(ints);
}

// Efface de la fin vers le début : une coupure pendant l'effacement laisse intact
// le début de l'ancien log, et l'enregistrement reprend à sa suite.
void flash_erase_all_logs(void) {
    uint32_t end = g_flash_log_max_size;
    while (end > 0) {
        uint32_t chunk = (end % FLASH_BLOCK_SIZE) ? (end % FLASH_BLOCK_SIZE) : FLASH_BLOCK_SIZE;
        end -= chunk;
        flash_erase_safe(g_flash_log_offset + end, chunk);
        tud_task();
    }
    g_logged_bytes = 0;
    page_fill = 0;
    page_first_frame = NO_FRAME_START;
    g_boot_id = 0;
}

// Vérifie si une page Flash de 256 octets est totalement vierge (0xFF)
static bool is_flash_page_erased(const uint8_t* base, uint32_t offset) {
    for (uint32_t i = 0; i < FLASH_PAGE_SIZE; i++) {
        if (base[offset + i] != 0xFF) {
            return false;
        }
    }
    return true;
}

static uint16_t crc16_ccitt(const uint8_t* data, uint32_t len) {
    uint16_t crc = 0xFFFF;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static bool is_page_valid(const uint8_t* page) {
    uint16_t stored = page[254] | ((uint16_t)page[255] << 8);
    return page[0] == PAGE_MAGIC && crc16_ccitt(page, 254) == stored;
}

// Retourne la position d'écriture (après la dernière page non vierge) et
// choisit le n° de démarrage : celui de la dernière page valide + 1.
uint32_t scan_existing_log_size(void) {
    const uint8_t* base = (const uint8_t*)(XIP_BASE + g_flash_log_offset);
    uint32_t end = LOG_USABLE_SIZE;

    while (end > 0 && is_flash_page_erased(base, end - FLASH_PAGE_SIZE)) {
        end -= FLASH_PAGE_SIZE;
    }

    g_boot_id = 0;
    for (uint32_t off = end; off > 0; off -= FLASH_PAGE_SIZE) {
        const uint8_t* page = base + off - FLASH_PAGE_SIZE;
        if (is_page_valid(page)) {
            g_boot_id = (uint8_t)(page[3] + 1);
            break;
        }
    }
    return end;
}

static bool is_log_full(void) {
    return (g_logged_bytes + FLASH_PAGE_SIZE) > LOG_USABLE_SIZE;
}

// Ajoute une trame au flux. Seules des pages complètes sont écrites en Flash.
// Retourne true si au moins une page a été écrite.
bool append_sample_to_flash(const uint8_t* sample_data, uint32_t len) {
    uint32_t src_offset = 0;
    bool page_written = false;

    if (is_log_full()) return false;
    if (page_first_frame == NO_FRAME_START) page_first_frame = (uint8_t)page_fill;

    while (src_offset < len && !is_log_full()) {
        uint32_t space_left = PAGE_DATA_SIZE - page_fill;
        uint32_t chunk = (len - src_offset < space_left) ? (len - src_offset) : space_left;

        memcpy(&page_buffer[PAGE_HEADER_SIZE + page_fill], &sample_data[src_offset], chunk);
        page_fill += chunk;
        src_offset += chunk;

        if (page_fill == PAGE_DATA_SIZE) {
            page_buffer[0] = PAGE_MAGIC;
            page_buffer[1] = (uint8_t)len;
            page_buffer[2] = page_first_frame;
            page_buffer[3] = g_boot_id;
            uint16_t crc = crc16_ccitt(page_buffer, 254);
            page_buffer[254] = (uint8_t)crc;
            page_buffer[255] = (uint8_t)(crc >> 8);

            flash_write_page_safe(g_flash_log_offset + g_logged_bytes, page_buffer);
            g_logged_bytes += FLASH_PAGE_SIZE;
            page_written = true;
            page_fill = 0;
            page_first_frame = NO_FRAME_START;
        }
    }
    return page_written;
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
    if (swd_transfer_retry(1, 0, 1, &addr) != 1) return false;

    uint32_t dummy = 0;
    if (swd_transfer(1, 1, 3, &dummy) != 1) return false;

    for (size_t i = 0; i < count - 1; i++) {
        if (swd_transfer(1, 1, 3, &buf[i]) != 1) {
            return false;
        }
    }

    if (swd_transfer_retry(0, 1, 3, &buf[count - 1]) != 1) return false;

    return true;
}

// Vérifie uniquement la validité du compteur de séquence (aucune contrainte sur les données)
static bool is_sample_complete_and_valid(const uint32_t *sample) {
    return (sample[0] != 0u) && (sample[0] != 0xFFFFFFFFu) && ((sample[0] & 1u) == 0u);
}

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
    uint32_t swd_err_streak = 0;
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
                swd_err_streak = 0;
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

            if (!is_log_full()) {
                if (!swd_connected) {
                    swd_connected = xmc_swd_init();
                    if (swd_connected) {
                        swd_err_streak = 0;
                        set_rgb_led(0, 25, 0);
                    } else {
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

                        // Vérifie seq pair/non nul et relecture identique
                        if (is_sample_complete_and_valid(sample)) {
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
                        uint32_t abort_val = 0x0000001Eu;
                        swd_transfer(0, 0, 0, &abort_val);

                        if (++swd_err_streak >= 5u) {
                            swd_connected = false;
                            swd_err_streak = 0;
                            blink_counter = 0;
                        }
                    } else {
                        swd_err_streak = 0;

                        if (frame_consistent) {
                            uint32_t current_seq = sample[0];

                            // Toute nouvelle valeur est enregistrée (évite seulement les doublons)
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
            } else {
                set_rgb_led(30, 0, 0); // Flash pleine
            }
        }
    }
}