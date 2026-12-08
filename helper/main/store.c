/*
 * Image store: the module image the helper keeps in its "image" partition.
 *
 * Each part has a fixed slot. A part only counts as present when it has been
 * received completely and its SHA-256 matched; the description (offset in the
 * module, size, hash, version) is then saved in NVS. Starting a new upload of
 * a part invalidates the old copy first, so a half-received part can never be
 * flashed.
 */
#include <string.h>
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "psa/crypto.h"
#include "helper.h"

static const char *TAG = "store";

#define ERASE_BLOCK 0x10000

static const struct {
    const char *name;
    uint32_t    slot;           // offset inside the image partition
    uint32_t    max_size;
    uint32_t    default_offset; // offset in the module's flash
} k_parts[PART_COUNT] = {
    [PART_BOOTLOADER] = { "bootloader", 0x000000, 0x007000, 0x1000  },
    [PART_TABLE]      = { "partitions", 0x010000, 0x001000, 0x8000  },
    [PART_APP]        = { "app",        0x100000, 0x700000, 0x10000 },
};

static const esp_partition_t *s_part;
static SemaphoreHandle_t s_lock;
static part_info_t s_info[PART_COUNT];

// The one upload in progress, if any.
static struct {
    bool                active;
    part_id_t           id;
    part_info_t         info;
    bool                have_expected;
    uint8_t             expected[32];
    uint32_t            received;
    uint32_t            erased_to;
    psa_hash_operation_t hash;
} s_up;

static void nvs_key(part_id_t id, char key[8])
{
    key[0] = 'p'; key[1] = 'a'; key[2] = 'r'; key[3] = 't';
    key[4] = (char)('0' + id); key[5] = 0;
}

static void save_info(part_id_t id)
{
    nvs_handle_t h;
    char key[8];
    nvs_key(id, key);
    if (nvs_open("store", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (s_info[id].magic == STORE_MAGIC) {
        nvs_set_blob(h, key, &s_info[id], sizeof(s_info[id]));
    } else {
        nvs_erase_key(h, key);
    }
    nvs_commit(h);
    nvs_close(h);
}

esp_err_t store_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (psa_crypto_init() != PSA_SUCCESS) {
        return ESP_FAIL;
    }
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "image");
    if (s_part == NULL) {
        ESP_LOGE(TAG, "no 'image' partition");
        return ESP_ERR_NOT_FOUND;
    }
    nvs_handle_t h;
    if (nvs_open("store", NVS_READONLY, &h) == ESP_OK) {
        for (int i = 0; i < PART_COUNT; i++) {
            char key[8];
            size_t len = sizeof(s_info[i]);
            nvs_key(i, key);
            if (nvs_get_blob(h, key, &s_info[i], &len) != ESP_OK || len != sizeof(s_info[i])) {
                memset(&s_info[i], 0, sizeof(s_info[i]));
            }
        }
        nvs_close(h);
    }
    for (int i = 0; i < PART_COUNT; i++) {
        if (s_info[i].magic == STORE_MAGIC) {
            ESP_LOGI(TAG, "%s: %u bytes @0x%x (%s)", k_parts[i].name,
                     (unsigned)s_info[i].size, (unsigned)s_info[i].target_offset, s_info[i].version);
        }
    }
    return ESP_OK;
}

const char *store_part_name(part_id_t id)
{
    return id < PART_COUNT ? k_parts[id].name : "?";
}

bool store_part_from_name(const char *name, part_id_t *id)
{
    for (int i = 0; i < PART_COUNT; i++) {
        if (strcmp(name, k_parts[i].name) == 0) {
            *id = i;
            return true;
        }
    }
    return false;
}

uint32_t store_default_offset(part_id_t id)
{
    return k_parts[id].default_offset;
}

uint32_t store_max_size(part_id_t id)
{
    return k_parts[id].max_size;
}

bool store_get(part_id_t id, part_info_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_info[id];
    xSemaphoreGive(s_lock);
    return out->magic == STORE_MAGIC;
}

static void abort_locked(void)
{
    if (s_up.active) {
        psa_hash_abort(&s_up.hash);
        s_up.active = false;
    }
}

esp_err_t store_begin(part_id_t id, uint32_t target_offset, uint32_t size,
                      const uint8_t *expected_sha, const char *version)
{
    if (id >= PART_COUNT || size == 0 || size > k_parts[id].max_size || (target_offset & 3)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (target_busy()) {
        return ESP_ERR_INVALID_STATE;   // the flasher is reading the store
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    abort_locked();   // a newer upload always wins over a stalled one

    memset(&s_info[id], 0, sizeof(s_info[id]));
    save_info(id);

    memset(&s_up, 0, sizeof(s_up));
    s_up.id = id;
    s_up.info.target_offset = target_offset;
    s_up.info.size = size;
    if (version) {
        strlcpy(s_up.info.version, version, sizeof(s_up.info.version));
    }
    if (expected_sha) {
        memcpy(s_up.expected, expected_sha, 32);
        s_up.have_expected = true;
    }
    s_up.hash = psa_hash_operation_init();
    esp_err_t err = psa_hash_setup(&s_up.hash, PSA_ALG_SHA_256) == PSA_SUCCESS ? ESP_OK : ESP_FAIL;
    s_up.active = err == ESP_OK;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "upload %s: %u bytes for 0x%x", k_parts[id].name, (unsigned)size, (unsigned)target_offset);
    return err;
}

esp_err_t store_write(part_id_t id, uint32_t offset, const void *data, size_t len)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (!s_up.active || s_up.id != id) {
        err = ESP_ERR_INVALID_STATE;
    } else if (offset != s_up.received) {
        err = ESP_ERR_INVALID_ARG;   // only sequential writes; the caller resumes at store_received()
    } else if (s_up.received + len > s_up.info.size) {
        err = ESP_ERR_INVALID_SIZE;
    }
    if (err == ESP_OK) {
        uint32_t slot = k_parts[id].slot;
        uint32_t end = s_up.received + len;
        while (s_up.erased_to < end && err == ESP_OK) {
            err = esp_partition_erase_range(s_part, slot + s_up.erased_to, ERASE_BLOCK);
            s_up.erased_to += ERASE_BLOCK;
        }
        if (err == ESP_OK) {
            err = esp_partition_write(s_part, slot + s_up.received, data, len);
        }
        if (err == ESP_OK) {
            psa_hash_update(&s_up.hash, data, len);
            s_up.received = end;
        } else {
            abort_locked();
        }
    }
    xSemaphoreGive(s_lock);
    return err;
}

bool store_upload_matches(part_id_t id, uint32_t target_offset, uint32_t size, const uint8_t *sha)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool same = s_up.active && s_up.id == id && s_up.info.target_offset == target_offset
        && s_up.info.size == size && s_up.have_expected && memcmp(s_up.expected, sha, 32) == 0;
    xSemaphoreGive(s_lock);
    return same;
}

uint32_t store_received(part_id_t id)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t r = (s_up.active && s_up.id == id) ? s_up.received : 0;
    xSemaphoreGive(s_lock);
    return r;
}

esp_err_t store_end(part_id_t id)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (!s_up.active || s_up.id != id) {
        err = ESP_ERR_INVALID_STATE;
    } else if (s_up.received != s_up.info.size) {
        err = ESP_ERR_INVALID_SIZE;
    } else {
        size_t hlen = 0;
        if (psa_hash_finish(&s_up.hash, s_up.info.sha256, 32, &hlen) != PSA_SUCCESS) {
            err = ESP_FAIL;
        } else if (s_up.have_expected && memcmp(s_up.expected, s_up.info.sha256, 32) != 0) {
            err = ESP_ERR_INVALID_CRC;
        }
        s_up.active = false;
    }
    if (err == ESP_OK) {
        uint8_t first = 0;
        esp_partition_read(s_part, k_parts[id].slot, &first, 1);
        // Bootloader and app are ESP images (0xE9); the table starts with 0xAA 0x50.
        if ((id != PART_TABLE && first != 0xE9) || (id == PART_TABLE && first != 0xAA)) {
            err = ESP_ERR_INVALID_VERSION;
        }
    }
    if (err == ESP_OK) {
        s_up.info.magic = STORE_MAGIC;
        s_info[id] = s_up.info;
        save_info(id);
        ESP_LOGI(TAG, "%s stored", k_parts[id].name);
    } else {
        ESP_LOGW(TAG, "%s rejected: %s", k_parts[id].name, esp_err_to_name(err));
    }
    xSemaphoreGive(s_lock);
    return err;
}

void store_abort(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    abort_locked();
    xSemaphoreGive(s_lock);
}

esp_err_t store_read(part_id_t id, uint32_t offset, void *buf, size_t len)
{
    if (offset + len > k_parts[id].max_size) {
        return ESP_ERR_INVALID_SIZE;
    }
    return esp_partition_read(s_part, k_parts[id].slot + offset, buf, len);
}

esp_err_t store_verify(part_id_t id)
{
    part_info_t info;
    if (!store_get(id, &info)) {
        return ESP_ERR_NOT_FOUND;
    }
    static uint8_t buf[4096];
    psa_hash_operation_t op = psa_hash_operation_init();
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        return ESP_FAIL;
    }
    for (uint32_t off = 0; off < info.size; off += sizeof(buf)) {
        size_t n = info.size - off < sizeof(buf) ? info.size - off : sizeof(buf);
        if (store_read(id, off, buf, n) != ESP_OK) {
            psa_hash_abort(&op);
            return ESP_FAIL;
        }
        psa_hash_update(&op, buf, n);
    }
    uint8_t sha[32];
    size_t hlen = 0;
    if (psa_hash_finish(&op, sha, sizeof(sha), &hlen) != PSA_SUCCESS) {
        return ESP_FAIL;
    }
    return memcmp(sha, info.sha256, 32) == 0 ? ESP_OK : ESP_ERR_INVALID_CRC;
}

void store_clear(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    abort_locked();
    for (int i = 0; i < PART_COUNT; i++) {
        memset(&s_info[i], 0, sizeof(s_info[i]));
        save_info(i);
    }
    xSemaphoreGive(s_lock);
}
