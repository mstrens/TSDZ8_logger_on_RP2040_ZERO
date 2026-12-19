#include "tusb.h"
#include "hardware/flash.h"
#include <string.h>

// Variables partagées avec main.cpp
extern uint32_t g_flash_log_offset;
extern uint32_t g_flash_log_max_size;
extern volatile uint32_t g_logged_bytes;
extern volatile bool g_usb_mounted;

#define DISK_BLOCK_SIZE  512
#define DISK_BLOCK_COUNT 4096 // Disque virtuel de 2 Mo

// Secteur de boot FAT12 standard
static const uint8_t boot_sector[512] = {
    0xEB, 0x3C, 0x90, 'M','S','D','O','S','5','.','0',
    0x00, 0x02,       // 512 octets par secteur
    0x01,             // 1 secteur par cluster
    0x01, 0x00,       // 1 secteur réservé
    0x02,             // 2 tables FAT
    0x10, 0x00,       // 16 entrées dans le répertoire racine (1 secteur)
    0x00, 0x10,       // 4096 secteurs au total (2 Mo)
    0xF8,             // Media descriptor
    0x0C, 0x00,       // 12 secteurs par FAT (suffisant pour 4096 clusters)
    0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x29,
    0x12, 0x34, 0x56, 0x78,
    'T','S','D','Z','8','_','L','O','G',' ',' ',
    'F','A','T','1','2',' ',' ',' ',
    [510] = 0x55, [511] = 0xAA
};

// Disposition des secteurs FAT12 :
// Secteur 0       : Boot sector
// Secteurs 1..12  : FAT 1
// Secteurs 13..24 : FAT 2
// Secteur 25      : Root Directory
// Secteur 26+     : Données (Cluster 2 = début de LOG.BIN)

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16], uint8_t product_rev[4]) {
    (void) lun;
    memcpy(vendor_id,  "TSDZ8   ", 8);
    memcpy(product_id, "SWD DataLogger  ", 16);
    memcpy(product_rev,"1.0 ", 4);
}

bool tud_msc_test_unit_ready_cb(uint8_t lun) {
    (void) lun;
    g_usb_mounted = true;
    return true;
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t* block_count, uint16_t* block_size) {
    (void) lun;
    *block_count = DISK_BLOCK_COUNT;
    *block_size  = DISK_BLOCK_SIZE;
}

bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start, bool load_eject) {
    (void) lun; (void) power_condition; (void) start; (void) load_eject;
    return true;
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void* buffer, uint32_t bufsize) {
    (void) lun; (void) offset;
    uint8_t* dst = (uint8_t*) buffer;
    memset(dst, 0, bufsize);

    if (lba == 0) {
        memcpy(dst, boot_sector, 512);
    }
    else if (lba >= 1 && lba <= 24) {
        // Génération dynamique de la chaîne de clusters FAT12
        uint32_t fat_sector = (lba <= 12) ? (lba - 1) : (lba - 13);
        uint32_t total_clusters = (g_logged_bytes + 511) / 512;
        uint8_t fat_tmp[12 * 512] = {0};

        fat_tmp[0] = 0xF8; fat_tmp[1] = 0xFF; fat_tmp[2] = 0xFF;
        for (uint32_t c = 0; c < total_clusters; c++) {
            uint16_t cluster = c + 2;
            uint16_t next = (c == total_clusters - 1) ? 0xFFF : (cluster + 1);
            uint32_t idx = (cluster * 3) / 2;
            if (cluster & 1) {
                fat_tmp[idx] = (fat_tmp[idx] & 0x0F) | ((next & 0x0F) << 4);
                fat_tmp[idx + 1] = (next >> 4) & 0xFF;
            } else {
                fat_tmp[idx] = next & 0xFF;
                fat_tmp[idx + 1] = (fat_tmp[idx + 1] & 0xF0) | ((next >> 8) & 0x0F);
            }
        }
        memcpy(dst, &fat_tmp[fat_sector * 512], 512);
    }
    else if (lba == 25) {
        // Entrée du répertoire racine : Volume Label + LOG.BIN
        memcpy(dst, "TSDZ8_LOG  ", 11);
        dst[11] = 0x08; // Volume Label

        uint8_t* entry = dst + 32;
        memcpy(entry, "LOG     BIN", 11);
        entry[11] = 0x20; // Archive
        entry[26] = 0x02; // Cluster de départ = 2
        entry[27] = 0x00;
        uint32_t fsize = g_logged_bytes;
        memcpy(&entry[28], &fsize, 4);
    }
    else if (lba >= 26) {
        // Lecture directe depuis la Flash XIP du RP2040
        uint32_t file_offset = (lba - 26) * 512;
        if (file_offset < g_logged_bytes) {
            uint32_t to_copy = g_logged_bytes - file_offset;
            if (to_copy > 512) to_copy = 512;
            const uint8_t* flash_ptr = (const uint8_t*)(XIP_BASE + g_flash_log_offset + file_offset);
            memcpy(dst, flash_ptr, to_copy);
        }
    }

    return (int32_t) bufsize;
}

bool tud_msc_is_writable_cb(uint8_t lun) {
    (void) lun;
    return false; // Lecteur en lecture seule pour protéger les données
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t* buffer, uint32_t bufsize) {
    (void) lun; (void) lba; (void) offset; (void) buffer;
    return (int32_t) bufsize;
}

int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void* buffer, uint16_t bufsize) {
    (void) lun; (void) buffer; (void) bufsize;
    if (scsi_cmd[0] == SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL) return 0;
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
    return -1;
}
