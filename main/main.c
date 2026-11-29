/*
 * CCORE X32 Bootloader
 * Target: ESP32 DevKit V1 (classic ESP32 / Xtensa LX6)
 * Framework: ESP-IDF 5.x
 *
 * Loads /SYSTEM/CCOREINIT.SYS from an SPI SD card into executable IRAM
 * and calls the image entry point.
 *
 * This is a reconstructed implementation. It is not claimed to be the
 * original source that was intended to be uploaded to the repository.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "driver/spi_common.h"
#include "driver/sdspi_host.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

/* -------------------------------------------------------------------------- */
/* Configuration                                                              */
/* -------------------------------------------------------------------------- */

#define TAG                     "CCORE-X32"

#define SD_MOUNT_POINT          "/sdcard"
#define KERNEL_PATH             SD_MOUNT_POINT "/SYSTEM/CCOREINIT.SYS"

/* SPI wiring used by the earlier Espy32 SD-card setup. */
#define PIN_NUM_MISO            19
#define PIN_NUM_MOSI            23
#define PIN_NUM_CLK             18
#define PIN_NUM_CS              5
#define SD_SPI_HOST              SPI2_HOST

#define KERNEL_MAX_SIZE         (2U * 1024U * 1024U)
#define KERNEL_HEADER_SIZE      12U
#define KERNEL_MAGIC            "CC32"
#define LOAD_BUFFER_SIZE        4096U
#define RESTART_DELAY_MS        8000U

/* -------------------------------------------------------------------------- */
/* Public error codes (kept aligned with the repository README)                */
/* -------------------------------------------------------------------------- */

typedef enum {
    ERROR_SD_MOUNT = 1,
    ERROR_KERNEL_NOT_FOUND = 2,
    ERROR_HEADER_READ = 3,
    ERROR_MAGIC_MISMATCH = 4,
    ERROR_INVALID_SIZE = 5,
    ERROR_EXEC_ALLOC = 6,
    ERROR_KERNEL_READ = 7,
    ERROR_INVALID_ENTRY = 8,
    WARNING_KERNEL_RETURN = 9
} ccore_error_t;

typedef void (*ccore_kernel_entry_t)(void);

static sdmmc_card_t *s_sd_card = NULL;

/* -------------------------------------------------------------------------- */
/* Small helpers                                                               */
/* -------------------------------------------------------------------------- */

static const char *error_name(ccore_error_t error)
{
    switch (error) {
        case ERROR_SD_MOUNT:          return "ERROR_SD_MOUNT";
        case ERROR_KERNEL_NOT_FOUND:  return "ERROR_KERNEL_NOT_FOUND";
        case ERROR_HEADER_READ:       return "ERROR_HEADER_READ";
        case ERROR_MAGIC_MISMATCH:    return "ERROR_MAGIC_MISMATCH";
        case ERROR_INVALID_SIZE:      return "ERROR_INVALID_SIZE";
        case ERROR_EXEC_ALLOC:        return "ERROR_EXEC_ALLOC";
        case ERROR_KERNEL_READ:       return "ERROR_KERNEL_READ";
        case ERROR_INVALID_ENTRY:     return "ERROR_INVALID_ENTRY";
        case WARNING_KERNEL_RETURN:   return "WARNING_KERNEL_RETURN";
        default:                      return "UNKNOWN_ERROR";
    }
}

static uint32_t read_u32_le(const uint8_t *p)
{
    return ((uint32_t)p[0])
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static void stop_with_error(ccore_error_t error)
{
    if (error == WARNING_KERNEL_RETURN) {
        ESP_LOGW(TAG, "WARNING %u: %s", (unsigned int)error, error_name(error));
    } else {
        ESP_LOGE(TAG, "BOOT FAILURE %u: %s", (unsigned int)error, error_name(error));
    }

    ESP_LOGW(TAG, "The bootloader will restart in %u seconds.",
             (unsigned int)(RESTART_DELAY_MS / 1000U));

    vTaskDelay(pdMS_TO_TICKS(RESTART_DELAY_MS));
    esp_restart();
}

/* -------------------------------------------------------------------------- */
/* SD-card initialization                                                      */
/* -------------------------------------------------------------------------- */

static esp_err_t mount_sd_card(void)
{
    ESP_LOGI(TAG, "Initializing SPI SD-card interface...");

    const spi_bus_config_t bus_config = {
        .mosi_io_num = PIN_NUM_MOSI,
        .miso_io_num = PIN_NUM_MISO,
        .sclk_io_num = PIN_NUM_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LOAD_BUFFER_SIZE
    };

    esp_err_t result = spi_bus_initialize(SD_SPI_HOST, &bus_config, SDSPI_DEFAULT_DMA);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize failed: %s", esp_err_to_name(result));
        return result;
    }

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_SPI_HOST;
    /* Use a conservative clock for common HW-203 breakout modules. */
    host.max_freq_khz = 10000;

    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = PIN_NUM_CS;
    slot_config.host_id = SD_SPI_HOST;

    const esp_vfs_fat_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 2,
        .allocation_unit_size = 16U * 1024U
    };

    result = esp_vfs_fat_sdspi_mount(
        SD_MOUNT_POINT,
        &host,
        &slot_config,
        &mount_config,
        &s_sd_card
    );

    if (result != ESP_OK) {
        ESP_LOGE(TAG, "SD-card mount failed: %s", esp_err_to_name(result));
        return result;
    }

    sdmmc_card_print_info(stdout, s_sd_card);
    ESP_LOGI(TAG, "SD card mounted at %s", SD_MOUNT_POINT);
    return ESP_OK;
}

/* -------------------------------------------------------------------------- */
/* Kernel image loader                                                         */
/* -------------------------------------------------------------------------- */

/*
 * Image header format (12 bytes, little-endian):
 *   [0..3]   Magic: "CC32"
 *   [4..7]   Payload size in bytes (uint32)
 *   [8..11]  Entry-point offset from the first payload byte (uint32)
 *
 * Payload bytes begin immediately after the 12-byte header.
 * The payload must be valid, position-independent Xtensa LX6 machine code.
 */
static ccore_error_t load_kernel_image(uint8_t **out_image,
                                       uint32_t *out_image_size,
                                       uint32_t *out_entry_offset)
{
    if (out_image == NULL || out_image_size == NULL || out_entry_offset == NULL) {
        return ERROR_HEADER_READ;
    }

    *out_image = NULL;
    *out_image_size = 0;
    *out_entry_offset = 0;

    struct stat file_stat;
    if (stat(KERNEL_PATH, &file_stat) != 0) {
        ESP_LOGE(TAG, "Kernel file not found: %s", KERNEL_PATH);
        return ERROR_KERNEL_NOT_FOUND;
    }

    if (file_stat.st_size < (off_t)KERNEL_HEADER_SIZE) {
        ESP_LOGE(TAG, "Kernel file is shorter than its header.");
        return ERROR_HEADER_READ;
    }

    FILE *kernel_file = fopen(KERNEL_PATH, "rb");
    if (kernel_file == NULL) {
        ESP_LOGE(TAG, "Could not open %s", KERNEL_PATH);
        return ERROR_KERNEL_NOT_FOUND;
    }

    uint8_t header[KERNEL_HEADER_SIZE];
    if (fread(header, 1, sizeof(header), kernel_file) != sizeof(header)) {
        fclose(kernel_file);
        return ERROR_HEADER_READ;
    }

    if (memcmp(header, KERNEL_MAGIC, 4) != 0) {
        ESP_LOGE(TAG, "Invalid kernel magic. Expected '" KERNEL_MAGIC "'.");
        fclose(kernel_file);
        return ERROR_MAGIC_MISMATCH;
    }

    const uint32_t image_size = read_u32_le(&header[4]);
    const uint32_t entry_offset = read_u32_le(&header[8]);

    if (image_size == 0 || image_size > KERNEL_MAX_SIZE) {
        ESP_LOGE(TAG, "Invalid kernel image size: %lu bytes",
                 (unsigned long)image_size);
        fclose(kernel_file);
        return ERROR_INVALID_SIZE;
    }

    const uint64_t expected_file_size = (uint64_t)KERNEL_HEADER_SIZE + image_size;
    if ((uint64_t)file_stat.st_size != expected_file_size) {
        ESP_LOGE(TAG, "File length does not match the size stored in the header.");
        fclose(kernel_file);
        return ERROR_KERNEL_READ;
    }

    /* Xtensa instructions are at least halfword-aligned. */
    if (entry_offset >= image_size || (entry_offset & 1U) != 0U) {
        ESP_LOGE(TAG, "Invalid kernel entry offset: 0x%08lx",
                 (unsigned long)entry_offset);
        fclose(kernel_file);
        return ERROR_INVALID_ENTRY;
    }

    const size_t allocation_size = ((size_t)image_size + 3U) & ~(size_t)3U;

    /*
     * EXEC selects instruction-capable memory. 32BIT is intentional:
     * classic ESP32 IRAM is accessed using aligned 32-bit memory operations.
     */
    uint8_t *executable_memory = heap_caps_malloc(
        allocation_size,
        MALLOC_CAP_EXEC | MALLOC_CAP_32BIT
    );

    if (executable_memory == NULL) {
        ESP_LOGE(TAG, "Could not allocate %u bytes of executable RAM.",
                 (unsigned int)allocation_size);
        fclose(kernel_file);
        return ERROR_EXEC_ALLOC;
    }

    uint8_t *read_buffer = heap_caps_malloc(
        LOAD_BUFFER_SIZE,
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT
    );

    if (read_buffer == NULL) {
        heap_caps_free(executable_memory);
        fclose(kernel_file);
        return ERROR_KERNEL_READ;
    }

    uint32_t *destination_words = (uint32_t *)executable_memory;
    size_t bytes_loaded = 0;
    bool read_failed = false;

    while (bytes_loaded < image_size) {
        size_t chunk_size = (size_t)image_size - bytes_loaded;
        if (chunk_size > LOAD_BUFFER_SIZE) {
            chunk_size = LOAD_BUFFER_SIZE;
        }

        const size_t bytes_read = fread(read_buffer, 1, chunk_size, kernel_file);
        if (bytes_read != chunk_size) {
            read_failed = true;
            break;
        }

        /*
         * Copy with aligned 32-bit stores. This avoids byte writes to classic
         * ESP32 instruction RAM. The final incomplete word is zero-padded.
         */
        for (size_t offset = 0; offset < chunk_size; offset += 4U) {
            uint8_t word_bytes[4] = { 0, 0, 0, 0 };
            size_t copy_size = chunk_size - offset;
            if (copy_size > sizeof(word_bytes)) {
                copy_size = sizeof(word_bytes);
            }
            memcpy(word_bytes, &read_buffer[offset], copy_size);

            const uint32_t word = (uint32_t)word_bytes[0]
                                | ((uint32_t)word_bytes[1] << 8)
                                | ((uint32_t)word_bytes[2] << 16)
                                | ((uint32_t)word_bytes[3] << 24);
            destination_words[(bytes_loaded + offset) / 4U] = word;
        }

        bytes_loaded += chunk_size;
    }

    heap_caps_free(read_buffer);
    fclose(kernel_file);

    if (read_failed || bytes_loaded != image_size) {
        heap_caps_free(executable_memory);
        ESP_LOGE(TAG, "Kernel payload could not be read completely.");
        return ERROR_KERNEL_READ;
    }

    __sync_synchronize();

    *out_image = executable_memory;
    *out_image_size = image_size;
    *out_entry_offset = entry_offset;

    ESP_LOGI(TAG, "Kernel loaded: %lu bytes", (unsigned long)image_size);
    ESP_LOGI(TAG, "Executable RAM base: %p", (void *)executable_memory);
    ESP_LOGI(TAG, "Entry offset: 0x%08lx", (unsigned long)entry_offset);

    return (ccore_error_t)0;
}

/* -------------------------------------------------------------------------- */
/* Boot sequence                                                               */
/* -------------------------------------------------------------------------- */

void app_main(void)
{
    ESP_LOGI(TAG, "CCORE X32 Bootloader starting...");
    ESP_LOGI(TAG, "Target: ESP32 DevKit V1 / Xtensa LX6");

    if (mount_sd_card() != ESP_OK) {
        stop_with_error(ERROR_SD_MOUNT);
    }

    uint8_t *kernel_image = NULL;
    uint32_t kernel_size = 0;
    uint32_t entry_offset = 0;

    const ccore_error_t load_result = load_kernel_image(
        &kernel_image,
        &kernel_size,
        &entry_offset
    );

    if (load_result != (ccore_error_t)0) {
        stop_with_error(load_result);
    }

    (void)kernel_size;

    ESP_LOGI(TAG, "Starting CCORE kernel...");
    ESP_LOGW(TAG, "Kernel runs in the current ESP-IDF application context.");
    fflush(stdout);

    ccore_kernel_entry_t kernel_entry =
        (ccore_kernel_entry_t)(kernel_image + entry_offset);

    kernel_entry();

    /* A kernel that returns is treated as the documented warning code 9. */
    ESP_LOGW(TAG, "CCORE kernel returned unexpectedly.");
    heap_caps_free(kernel_image);
    stop_with_error(WARNING_KERNEL_RETURN);
}
