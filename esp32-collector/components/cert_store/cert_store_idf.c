/**
 * @file cert_store_idf.c
 * @brief cert_store 的 esp_partition 后端（**IDF 专用**；宿主测试用 RAM 假实现）
 *
 * 为什么单独一个文件：本文件只做"把字节搬到 certs 分区的某个偏移"，
 * 没有任何判断（判断全在 cert_store.c / cert_store_codec.c，宿主可测）。
 * 把 IDF 调用与判断混在一起，判断就再也测不到了（本仓 D-24 门禁的口径）。
 *
 * 分区布局（与 cert_store.h 的常量**同源**，此处不重抄数字）：
 *     certs, data, 0x40, <offset>, 0x10000   —— 两个 32 KB 槽 A/B
 */
#include "cert_store.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "esp_partition.h"

static const esp_partition_t *s_part;
static bool s_lookup_done;

static const esp_partition_t *partition(void)
{
    if (!s_lookup_done) {
        /* 标签查找（而不是写死偏移）：分区表由构建脚本选，固件不该有第二份偏移。
         * 分区不存在（旧布局设备）=> NULL => cert_store 回退旧 NVS。 */
        s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                         ESP_PARTITION_SUBTYPE_ANY,
                                         CERT_STORE_PARTITION_LABEL);
        s_lookup_done = true;
    }
    return s_part;
}

static esp_err_t cert_slot_range(cert_slot_t slot, size_t offset, size_t len,
                                 size_t *abs_out)
{
    if (slot != CERT_SLOT_A && slot != CERT_SLOT_B) return ESP_ERR_INVALID_ARG;
    if (offset > CERT_STORE_SLOT_BYTES || len > CERT_STORE_SLOT_BYTES - offset) {
        return ESP_ERR_INVALID_ARG;
    }
    *abs_out = (size_t)slot * (size_t)CERT_STORE_SLOT_BYTES + offset;
    return ESP_OK;
}

static esp_err_t part_read(void *ctx, cert_slot_t slot, size_t offset,
                           uint8_t *buf, size_t len)
{
    (void)ctx;
    const esp_partition_t *p = partition();
    if (p == NULL) return ESP_ERR_NOT_FOUND;
    if (buf == NULL) return ESP_ERR_INVALID_ARG;

    size_t abs = 0;
    esp_err_t err = cert_slot_range(slot, offset, len, &abs);
    if (err != ESP_OK) return err;

    return esp_partition_read(p, abs, buf, len);
}

static esp_err_t part_write(void *ctx, cert_slot_t slot, size_t offset,
                            const uint8_t *buf, size_t len)
{
    (void)ctx;
    const esp_partition_t *p = partition();
    if (p == NULL) return ESP_ERR_NOT_FOUND;
    if (buf == NULL) return ESP_ERR_INVALID_ARG;
    /* esp_partition_write 的对齐要求：长度必须是 4 的倍数（cert_store_record_bytes
     * 已向上取整；这里再挡一次，避免把"对齐"变成调用方的记忆）。 */
    if ((len & 0x3u) != 0u) return ESP_ERR_INVALID_SIZE;

    size_t abs = 0;
    esp_err_t err = cert_slot_range(slot, offset, len, &abs);
    if (err != ESP_OK) return err;

    return esp_partition_write(p, abs, buf, len);
}

static esp_err_t part_erase(void *ctx, cert_slot_t slot)
{
    (void)ctx;
    const esp_partition_t *p = partition();
    if (p == NULL) return ESP_ERR_NOT_FOUND;

    size_t abs = 0;
    esp_err_t err = cert_slot_range(slot, 0, CERT_STORE_SLOT_BYTES, &abs);
    if (err != ESP_OK) return err;

    return esp_partition_erase_range(p, abs, (size_t)CERT_STORE_SLOT_BYTES);
}

/** flash 扇区大小（esp_partition_erase_range 的对齐粒度）。 */
#define CERT_FLASH_SECTOR_BYTES 0x1000u

/** 仅改写槽头：read-modify-erase-write 首个扇区。
 *  证书包从 0x40 开始，落在同一扇区里 ⇒ 必须把该扇区其余字节读出来再写回，
 *  否则激活会把证书包开头擦掉。 */
static esp_err_t part_write_header(void *ctx, cert_slot_t slot,
                                   const uint8_t header[CERT_SLOT_HEADER_BYTES])
{
    (void)ctx;
    const esp_partition_t *p = partition();
    if (p == NULL) return ESP_ERR_NOT_FOUND;
    if (header == NULL) return ESP_ERR_INVALID_ARG;

    size_t abs = 0;
    esp_err_t err = cert_slot_range(slot, 0, CERT_FLASH_SECTOR_BYTES, &abs);
    if (err != ESP_OK) return err;

    uint8_t *sector = (uint8_t *)malloc(CERT_FLASH_SECTOR_BYTES);
    if (sector == NULL) return ESP_ERR_NO_MEM;

    err = esp_partition_read(p, abs, sector, CERT_FLASH_SECTOR_BYTES);
    if (err == ESP_OK) {
        memcpy(sector, header, CERT_SLOT_HEADER_BYTES);
        err = esp_partition_erase_range(p, abs, CERT_FLASH_SECTOR_BYTES);
    }
    if (err == ESP_OK) {
        err = esp_partition_write(p, abs, sector, CERT_FLASH_SECTOR_BYTES);
    }
    free(sector);
    return err;
}

static const cert_store_io_t s_partition_io = {
    .read  = part_read,
    .write = part_write,
    .erase = part_erase,
    .write_header = part_write_header,
    .ctx   = NULL,
};

/** cert_store_init() 的默认后端：certs 分区不存在时返回 NULL（=> 旧 NVS 回退）。 */
const cert_store_io_t *cert_store_default_io(void)
{
    return (partition() != NULL) ? &s_partition_io : NULL;
}
