#include "note4_epd.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <new>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "note4_log_event.h"
#include "ssd2683_waveform.h"

namespace {

constexpr char kTag[] = "epd";
constexpr int kWidth = NOTE4_EPD_PANEL_WIDTH;
constexpr int kHeight = NOTE4_EPD_PANEL_HEIGHT;
static_assert(kWidth % NOTE4_EPD_TILE_COLUMNS == 0,
              "EPD panel width must be divisible by tile columns");
static_assert(kHeight % NOTE4_EPD_TILE_ROWS == 0,
              "EPD panel height must be divisible by tile rows");
constexpr int kTileWidth = kWidth / NOTE4_EPD_TILE_COLUMNS;
constexpr int kTileHeight = kHeight / NOTE4_EPD_TILE_ROWS;
constexpr int kBwStride = kWidth / 8;
constexpr int kNativeStride = kWidth / 4;
constexpr size_t kMaxTransferSize = 1024;
constexpr int64_t kExternalRefreshTimeoutUs = 5LL * 1000 * 1000;
constexpr TickType_t kLockTimeout = std::max<TickType_t>(1, pdMS_TO_TICKS(100));

class MutexGuard {
public:
    explicit MutexGuard(SemaphoreHandle_t mutex) : mutex_(mutex) {
        locked_ = mutex_ != nullptr && xSemaphoreTake(mutex_, kLockTimeout) == pdTRUE;
    }
    ~MutexGuard() {
        if (locked_) {
            xSemaphoreGive(mutex_);
        }
    }
    bool locked() const { return locked_; }

private:
    SemaphoreHandle_t mutex_ = nullptr;
    bool locked_ = false;
};

struct HeapCapsDeleter {
    void operator()(uint8_t* ptr) const noexcept {
        if (ptr != nullptr) {
            heap_caps_free(ptr);
        }
    }
};
using HeapCapsBuffer = std::unique_ptr<uint8_t, HeapCapsDeleter>;

uint8_t ReadPackedBit(const uint8_t* data, size_t stride, int x, int y) {
    return static_cast<uint8_t>((data[static_cast<size_t>(y) * stride + x / 8] >>
                                 (7 - (x & 7))) &
                                1U);
}

void WritePackedBit(uint8_t* data, size_t stride, int x, int y, uint8_t bit) {
    uint8_t& value = data[static_cast<size_t>(y) * stride + x / 8];
    const uint8_t mask = static_cast<uint8_t>(1U << (7 - (x & 7)));
    if (bit != 0) {
        value |= mask;
    } else {
        value &= static_cast<uint8_t>(~mask);
    }
}

esp_err_t ValidatePatch(const note4_epd_rect_t* rect, const uint8_t* pixels,
                         size_t size) {
    if (rect == nullptr || pixels == nullptr || rect->x < 0 || rect->y < 0 ||
        rect->x >= kWidth || rect->y >= kHeight ||
        rect->width <= 0 || rect->height <= 0 ||
        rect->width > kWidth - rect->x || rect->height > kHeight - rect->y) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t stride = static_cast<size_t>((rect->width + 7) / 8);
    return size == stride * static_cast<size_t>(rect->height)
        ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

}  // namespace

struct note4_epd_t {
    explicit note4_epd_t(const note4_epd_config_t& value) : config(value) {
        metrics.temperature_sampled_us = -1;
        note4_epd_calibration_default(&calibration);
    }

    note4_epd_config_t config = {};
    spi_device_handle_t spi = nullptr;
    SemaphoreHandle_t mutex = nullptr;
    HeapCapsBuffer shadow;
    HeapCapsBuffer dma_buffer;
    bool owns_bus = false;
    bool bus_initialized = false;
    bool receive_mode = false;
    bool powered = false;
    bool controller_ready = false;
    bool internal_power_on = false;
    bool shadow_valid = false;
    note4_epd_metrics_t metrics{};
    note4_epd_calibration_t calibration{};
    int8_t last_temperature_c = 25;

    note4_epd_diff_t Analyze(const note4_epd_rect_t& rect,
                              const uint8_t* pixels, bool count_transitions = true) const {
        const size_t stride = static_cast<size_t>((rect.width + 7) / 8);
        const unsigned shift = rect.x & 7;
        uint32_t changed_pixels = 0;
        note4_epd_diff_t result{};
        int left = rect.width, right = -1, top = rect.height, bottom = -1;
        for (int y = 0; y < rect.height; ++y) {
            const auto* old_row = shadow.get() + static_cast<size_t>(rect.y + y) * kBwStride;
            const auto* new_row = pixels + static_cast<size_t>(y) * stride;
            for (size_t column = 0; column < stride; ++column) {
                const int x = static_cast<int>(column) * 8;
                const int old_column = (rect.x + x) / 8;
                uint8_t old_bits = static_cast<uint8_t>(old_row[old_column] << shift);
                if (shift != 0 && old_column + 1 < kBwStride) {
                    old_bits |= static_cast<uint8_t>(old_row[old_column + 1] >> (8 - shift));
                }
                const int valid_bits = std::min(8, rect.width - x);
                const auto mask = static_cast<uint8_t>(0xffu << (8 - valid_bits));
                const uint8_t difference = (old_bits ^ new_row[column]) & mask;
                if (difference == 0) continue;
                changed_pixels += __builtin_popcount(static_cast<unsigned>(difference));
                if (count_transitions) {
                    // A packed byte can cross one tile boundary.
                    for (int bit = 0; bit < valid_bits;) {
                        const int absolute_x = rect.x + x + bit;
                        const int bits = std::min(valid_bits - bit, kTileWidth - absolute_x % kTileWidth);
                        const auto segment = static_cast<uint8_t>(0xffu << (8 - bits)) >> bit;
                        const unsigned changed = difference & segment;
                        auto& tile = result.tiles[((rect.y + y) / kTileHeight) * NOTE4_EPD_TILE_COLUMNS +
                                                  absolute_x / kTileWidth];
                        const auto rising = __builtin_popcount(changed & new_row[column]);
                        tile.black_to_white += rising;
                        tile.white_to_black += __builtin_popcount(changed) - rising;
                        bit += bits;
                    }
                }
                // Skip equal bytes, then resolve the two horizontal pixel edges.
                int first = 0, last = valid_bits - 1;
                while ((difference & (0x80u >> first)) == 0) ++first;
                while ((difference & (0x80u >> last)) == 0) --last;
                left = std::min(left, x + first);
                right = std::max(right, x + last);
                top = std::min(top, y);
                bottom = y;
            }
        }
        if (right < left) return {};
        result.dirty = {rect.x + left, rect.y + top, right - left + 1, bottom - top + 1};
        result.changed_pixels = changed_pixels;
        return result;
    }

    void SetCs(int level) { gpio_set_level(config.pin_cs, level); }
    void SetDc(int level) { gpio_set_level(config.pin_dc, level); }
    void SetReset(int level) { gpio_set_level(config.pin_reset, level); }

    esp_err_t ConfigureSpi(bool receive) {
        if (spi != nullptr) {
            esp_err_t err = spi_bus_remove_device(spi);
            if (err != ESP_OK) {
                return err;
            }
            spi = nullptr;
        }
        if (bus_initialized && owns_bus) {
            esp_err_t err = spi_bus_free(config.spi_host);
            if (err != ESP_OK) {
                return err;
            }
            bus_initialized = false;
        }

        if (!config.initialize_spi_bus && receive) {
            return ESP_ERR_NOT_SUPPORTED;
        }

        if (config.initialize_spi_bus) {
            spi_bus_config_t bus_config = {};
            bus_config.miso_io_num = receive ? config.pin_mosi : -1;
            bus_config.mosi_io_num = receive ? -1 : config.pin_mosi;
            bus_config.sclk_io_num = config.pin_sclk;
            bus_config.quadwp_io_num = -1;
            bus_config.quadhd_io_num = -1;
            bus_config.max_transfer_sz = kMaxTransferSize;
            esp_err_t err = spi_bus_initialize(config.spi_host, &bus_config,
                                               SPI_DMA_CH_AUTO);
            if (err != ESP_OK) {
                return err;
            }
            owns_bus = true;
            bus_initialized = true;
        }

        spi_device_interface_config_t device_config = {};
        device_config.spics_io_num = -1;
        device_config.clock_speed_hz = receive ? std::min(config.spi_clock_hz, 8000000)
                                               : config.spi_clock_hz;
        device_config.mode = 0;
        device_config.queue_size = 1;
        esp_err_t err = spi_bus_add_device(config.spi_host, &device_config, &spi);
        if (err != ESP_OK) {
            if (owns_bus && bus_initialized) {
                spi_bus_free(config.spi_host);
                bus_initialized = false;
            }
            return err;
        }
        receive_mode = receive;
        return ESP_OK;
    }

    esp_err_t Transmit(const uint8_t* data, size_t size, bool ram = false) {
        if (spi == nullptr || data == nullptr || size == 0) {
            return ESP_ERR_INVALID_STATE;
        }
        size_t offset = 0;
        while (offset < size) {
            const size_t chunk = std::min(kMaxTransferSize, size - offset);
            spi_transaction_t transaction = {};
            transaction.length = chunk * 8;
            if (chunk <= sizeof(transaction.tx_data)) {
                transaction.flags = SPI_TRANS_USE_TXDATA;
                std::memcpy(transaction.tx_data, data + offset, chunk);
            } else {
                if (!dma_buffer) {
                    return ESP_ERR_INVALID_STATE;
                }
                std::memcpy(dma_buffer.get(), data + offset, chunk);
                transaction.tx_buffer = dma_buffer.get();
            }
            const esp_err_t err = spi_device_polling_transmit(spi, &transaction);
            if (err != ESP_OK) {
                return err;
            }
            metrics.spi_bytes += chunk;
            if (ram) metrics.ram_bytes += chunk;
            offset += chunk;
        }
        return ESP_OK;
    }

    esp_err_t SendCommand(uint8_t command) {
        SetDc(0);
        SetCs(0);
        const esp_err_t err = Transmit(&command, 1);
        SetCs(1);
        return err;
    }

    esp_err_t SendData(uint8_t data) {
        SetDc(1);
        SetCs(0);
        const esp_err_t err = Transmit(&data, 1);
        SetCs(1);
        return err;
    }

    esp_err_t SendBytes(const uint8_t* data, size_t size, bool ram = false) {
        SetDc(1);
        SetCs(0);
        const esp_err_t err = Transmit(data, size, ram);
        SetCs(1);
        return err;
    }

    esp_err_t ReadData(uint8_t* value) {
        if (value == nullptr || !owns_bus) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        esp_err_t err = ConfigureSpi(true);
        if (err != ESP_OK) {
            return err;
        }
        SetDc(1);
        SetCs(0);
        spi_transaction_t transaction = {};
        transaction.length = 8;
        transaction.flags = SPI_TRANS_USE_RXDATA;
        err = spi_device_polling_transmit(spi, &transaction);
        if (err == ESP_OK) {
            *value = transaction.rx_data[0];
            ++metrics.spi_bytes;
        }
        SetCs(1);
        const esp_err_t restore_err = ConfigureSpi(false);
        return err != ESP_OK ? err : restore_err;
    }

    esp_err_t WaitBusy(const char* operation, int64_t timeout_us = -1, bool refresh = false) {
        if (timeout_us < 0) {
            timeout_us = static_cast<int64_t>(config.busy_timeout_ms) * 1000;
        }
        const int64_t start = esp_timer_get_time();
        esp_err_t result = ESP_OK;
        while (gpio_get_level(config.pin_busy) == 0) {
            if (esp_timer_get_time() - start >= timeout_us) {
                NOTE4_LOGE(kTag, "busy_timeout", "operation=%s",
                           note4::log::Token(operation).c_str());
                result = ESP_ERR_TIMEOUT;
                break;
            }
            vTaskDelay(std::max<TickType_t>(1, pdMS_TO_TICKS(10)));
        }
        const auto duration = std::max<int64_t>(0, esp_timer_get_time() - start);
        metrics.busy_us += duration;
        if (refresh) metrics.refresh_busy_us += duration;
        return result;
    }

    esp_err_t HardwareReset() {
        SetReset(1);
        vTaskDelay(pdMS_TO_TICKS(10));
        SetReset(0);
        vTaskDelay(pdMS_TO_TICKS(20));
        SetReset(1);
        vTaskDelay(pdMS_TO_TICKS(10));
        return WaitBusy("reset");
    }

    esp_err_t SelectOtp() {
        esp_err_t err = SendCommand(0x00);
        if (err == ESP_OK) err = SendData(0x2F);
        if (err == ESP_OK) err = SendData(0x0E);
        if (err == ESP_OK) err = SendCommand(0xE9);
        if (err == ESP_OK) err = SendData(0x01);
        if (err == ESP_OK) err = WaitBusy("OTP init");
        controller_ready = err == ESP_OK;
        return err;
    }

    esp_err_t PrepareOtpRefresh() {
        if (!powered) {
            return ESP_ERR_INVALID_STATE;
        }
        // SSD2683 does not reliably accept a second refresh after its internal
        // power-off command without a fresh reset/OTP selection. The physical
        // image is retained, so this is also safe before a transition-based
        // partial refresh.
        internal_power_on = false;
        controller_ready = false;
        esp_err_t err = HardwareReset();
        if (err == ESP_OK) {
            err = SelectOtp();
        }
        return err;
    }

    esp_err_t PowerOnLocked() {
        if (powered && controller_ready) {
            return ESP_OK;
        }
        gpio_hold_dis(config.pin_power);
        esp_err_t err = gpio_set_level(config.pin_power, 1);
        gpio_hold_en(config.pin_power);
        if (err != ESP_OK) {
            return err;
        }
        powered = true;
        vTaskDelay(pdMS_TO_TICKS(10));
        err = HardwareReset();
        if (err == ESP_OK) {
            err = SelectOtp();
        }
        if (err != ESP_OK) {
            PowerOffLocked();
        }
        return err;
    }

    esp_err_t PowerOffLocked() {
        esp_err_t result = ESP_OK;
        if (powered && internal_power_on && spi != nullptr) {
            result = SendCommand(0x02);
            if (result == ESP_OK) result = SendData(0x00);
            if (result == ESP_OK) result = WaitBusy("power off");
        }
        gpio_hold_dis(config.pin_power);
        const esp_err_t gpio_err = gpio_set_level(config.pin_power, 0);
        gpio_hold_en(config.pin_power);
        if (result == ESP_OK) {
            result = gpio_err;
        }
        powered = false;
        controller_ready = false;
        internal_power_on = false;
        return result;
    }

    esp_err_t SetTemperatureForOtp() {
        esp_err_t err = SendCommand(0x40);
        if (err == ESP_OK) err = WaitBusy("temperature read");
        uint8_t temperature = 25;
        if (err == ESP_OK && owns_bus) {
            err = ReadData(&temperature);
            if (err == ESP_OK) {
                // Keep the established OTP encoding. Unqualified negative/error
                // byte encodings are unknown observations, never a fake 25 C.
                metrics.temperature_centi_c = temperature <= 85 ? temperature * 100 : 0;
                metrics.temperature_sampled_us = temperature <= 85 ? esp_timer_get_time() : -1;
                if (temperature <= 85) {
                    last_temperature_c = static_cast<int8_t>(temperature);
                }
            }
        }
        if (err == ESP_ERR_NOT_SUPPORTED) {
            temperature = 25;
            err = ESP_OK;
        }
        uint8_t encoded = 244;
        if (temperature <= 5) encoded = 232;
        else if (temperature <= 10) encoded = 235;
        else if (temperature <= 20) encoded = 238;
        else if (temperature <= 30) encoded = 241;
        else if (temperature <= 127) encoded = 244;
        if (err == ESP_OK) err = SendCommand(0xE0);
        if (err == ESP_OK) err = SendData(0x02);
        if (err == ESP_OK) err = SendCommand(0xE6);
        if (err == ESP_OK) err = SendData(encoded);
        if (err == ESP_OK) err = SendCommand(0xA5);
        if (err == ESP_OK) err = WaitBusy("temperature activate");
        if (err == ESP_OK) vTaskDelay(pdMS_TO_TICKS(10));
        return err;
    }

    esp_err_t TriggerOtpRefresh() {
        esp_err_t err = SendCommand(0x04);
        if (err == ESP_OK) err = WaitBusy("internal power on");
        if (err == ESP_OK) internal_power_on = true;
        if (err != ESP_OK) {
            controller_ready = false;
            internal_power_on = false;
            return err;
        }
        if (err == ESP_OK) err = SendCommand(0x12);
        if (err == ESP_OK) err = SendData(0x00);
        if (err == ESP_OK) {
            ++metrics.refresh_triggers;
            err = WaitBusy("display refresh", -1, true);
        }
        if (err != ESP_OK) {
            // Do not issue 0x02 while BUSY is still asserted. Mark the
            // controller unusable so power_off() cuts the external rail.
            controller_ready = false;
            internal_power_on = false;
            return err;
        }
        err = SendCommand(0x02);
        if (err == ESP_OK) err = SendData(0x00);
        if (err == ESP_OK) err = WaitBusy("internal power off");
        internal_power_on = false;
        if (err != ESP_OK) {
            controller_ready = false;
        }
        return err;
    }

    esp_err_t WriteOtpFrame(const uint8_t* framebuffer) {
        esp_err_t err = SetTemperatureForOtp();
        if (err == ESP_OK) err = SendCommand(0x10);
        std::array<uint8_t, kNativeStride> line = {};
        for (int y = 0; err == ESP_OK && y < kHeight; ++y) {
            for (int source_byte = 0; source_byte < kBwStride; ++source_byte) {
                const uint8_t input = framebuffer[static_cast<size_t>(y) * kBwStride +
                                                  source_byte];
                uint8_t first = 0;
                uint8_t second = 0;
                for (int bit = 0; bit < 8; ++bit) {
                    const uint8_t pixel = static_cast<uint8_t>((input >> (7 - bit)) & 1U);
                    if (bit < 4) {
                        first |= static_cast<uint8_t>(pixel << (6 - bit * 2));
                    } else {
                        second |= static_cast<uint8_t>(pixel << (14 - bit * 2));
                    }
                }
                line[static_cast<size_t>(source_byte) * 2] = first;
                line[static_cast<size_t>(source_byte) * 2 + 1] = second;
            }
            err = SendBytes(line.data(), line.size(), true);
        }
        if (err == ESP_OK) err = TriggerOtpRefresh();
        return err;
    }

    esp_err_t DisplayOtpWhiteBase() {
        std::array<uint8_t, kNativeStride> white_line = {};
        white_line.fill(0x55);
        esp_err_t err = SetTemperatureForOtp();
        if (err == ESP_OK) err = SendCommand(0x10);
        for (int y = 0; err == ESP_OK && y < kHeight; ++y) {
            err = SendBytes(white_line.data(), white_line.size(), true);
        }
        if (err == ESP_OK) err = TriggerOtpRefresh();
        return err;
    }

    esp_err_t SetPartialWindow(int x0, int y0, int x1, int y1) {
        esp_err_t err = SendCommand(0x83);
        const uint8_t values[] = {
            static_cast<uint8_t>((x0 >> 8) & 0x03), static_cast<uint8_t>(x0),
            static_cast<uint8_t>((x1 >> 8) & 0x03), static_cast<uint8_t>(x1),
            static_cast<uint8_t>((y0 >> 8) & 0x03), static_cast<uint8_t>(y0),
            static_cast<uint8_t>((y1 >> 8) & 0x03), static_cast<uint8_t>(y1), 0x01};
        for (uint8_t value : values) {
            if (err == ESP_OK) err = SendData(value);
        }
        return err;
    }

    esp_err_t InitExternalWaveform(const uint8_t* waveform, size_t size) {
        if (waveform == nullptr || size != ssd2683_waveform::kWaveformSize) {
            return ESP_ERR_INVALID_ARG;
        }
        esp_err_t err = HardwareReset();
        if (err == ESP_OK) err = SendCommand(0x00);
        if (err == ESP_OK) err = SendData(0x2F);
        if (err == ESP_OK) err = SendData(0x8E);
        if (err == ESP_OK) err = SendCommand(0x01);
        const uint8_t power_values[] = {0x07, waveform[0], waveform[1], waveform[2],
                                        waveform[3], waveform[4]};
        for (uint8_t value : power_values) {
            if (err == ESP_OK) err = SendData(value);
        }
        if (err == ESP_OK) err = SendCommand(0x30);
        if (err == ESP_OK) err = SendData(waveform[6]);
        if (err == ESP_OK) err = SendCommand(0x82);
        if (err == ESP_OK) err = SendData(waveform[5]);
        if (err == ESP_OK) err = SendCommand(0x06);
        const uint8_t booster[] = {0x0F, 0x8B, 0x9C, 0xAA};
        for (uint8_t value : booster) {
            if (err == ESP_OK) err = SendData(value);
        }
        if (err == ESP_OK) err = SendCommand(0xE7);
        if (err == ESP_OK) err = SendData(0x98);
        if (err == ESP_OK) err = SendCommand(0x50);
        if (err == ESP_OK) err = SendData(0x37);
        if (err == ESP_OK) err = SendCommand(0x61);
        const uint8_t resolution[] = {0x01, 0x90, 0x01, 0x2C};
        for (uint8_t value : resolution) {
            if (err == ESP_OK) err = SendData(value);
        }
        if (err == ESP_OK) err = SendCommand(0x62);
        if (err == ESP_OK) err = SendData(0x64);
        if (err == ESP_OK) err = SendData(0x53);
        if (err == ESP_OK) err = SendCommand(0x65);
        for (int i = 0; err == ESP_OK && i < 4; ++i) err = SendData(0x00);
        if (err == ESP_OK) err = SendCommand(0xE9);
        if (err == ESP_OK) err = SendData(0x01);
        if (err == ESP_OK) err = WaitBusy("external waveform init");
        if (err == ESP_OK) err = SendCommand(0x20);
        if (err == ESP_OK) err = SendBytes(waveform, size);
        controller_ready = err == ESP_OK;
        return err;
    }

    esp_err_t LoadExternalWaveform(const uint8_t* waveform, size_t size) {
        if (waveform == nullptr || size != ssd2683_waveform::kWaveformSize) {
            return ESP_ERR_INVALID_ARG;
        }
        esp_err_t err = WaitBusy("external waveform reload");
        if (err == ESP_OK) err = SendCommand(0x30);
        if (err == ESP_OK) err = SendData(waveform[6]);
        if (err == ESP_OK) err = SendCommand(0x20);
        if (err == ESP_OK) err = SendBytes(waveform, size);
        return err;
    }

    esp_err_t WriteGrayPass(int pass, const uint8_t* framebuffer, unsigned bits) {
        esp_err_t err = SendCommand(0x10);
        if (err == ESP_OK) err = WaitBusy(bits == 2 ? "2bpp RAM write" : "4bpp RAM write");
        std::array<uint8_t, kNativeStride> line = {};
        for (int y = 0; err == ESP_OK && y < kHeight; ++y) {
            for (int byte_x = 0; byte_x < kNativeStride; ++byte_x) {
                const size_t source =
                    static_cast<size_t>(y) * kWidth * bits / 8 + byte_x * (bits / 2);
                line[byte_x] =
                    bits == 2
                        ? ssd2683_waveform::kPackedGray4Codes[pass][framebuffer[source]]
                        : static_cast<uint8_t>(
                              (ssd2683_waveform::kPackedCodes[pass][framebuffer[source]] << 4) |
                              ssd2683_waveform::kPackedCodes[pass][framebuffer[source + 1]]);
            }
            err = SendBytes(line.data(), line.size(), true);
        }
        return err;
    }

    esp_err_t TriggerExternalBatch(bool power_on) {
        esp_err_t err = ESP_OK;
        if (power_on) {
            err = SendCommand(0x04);
            if (err == ESP_OK) err = WaitBusy("external power on");
            if (err == ESP_OK) internal_power_on = true;
            if (err == ESP_OK) vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (err == ESP_OK) err = SendCommand(0x12);
        if (err == ESP_OK) err = SendData(0x00);
        if (err == ESP_OK) {
            ++metrics.refresh_triggers;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (err == ESP_OK) {
            err = WaitBusy("external display refresh", kExternalRefreshTimeoutUs, true);
        }
        return err;
    }

    esp_err_t RestoreOtp() {
        internal_power_on = false;
        esp_err_t err = HardwareReset();
        if (err == ESP_OK) err = SelectOtp();
        return err;
    }
};

extern "C" void note4_epd_get_default_config(note4_epd_config_t* config) {
    if (config == nullptr) {
        return;
    }
    *config = {};
    config->spi_host = SPI3_HOST;
    config->pin_dc = GPIO_NUM_10;
    config->pin_cs = GPIO_NUM_11;
    config->pin_sclk = GPIO_NUM_12;
    config->pin_mosi = GPIO_NUM_13;
    config->pin_reset = GPIO_NUM_9;
    config->pin_busy = GPIO_NUM_8;
    config->pin_power = GPIO_NUM_6;
    config->spi_clock_hz = 20 * 1000 * 1000;
    config->busy_timeout_ms = 2000;
    config->initialize_spi_bus = true;
}

extern "C" esp_err_t note4_epd_new(const note4_epd_config_t* config,
                                      note4_epd_handle_t* out_handle) {
    if (out_handle != nullptr) {
        *out_handle = nullptr;
    }
    if (config == nullptr || out_handle == nullptr || config->spi_clock_hz <= 0 ||
        config->busy_timeout_ms == 0 ||
        !GPIO_IS_VALID_OUTPUT_GPIO(config->pin_cs) ||
        !GPIO_IS_VALID_OUTPUT_GPIO(config->pin_dc) ||
        !GPIO_IS_VALID_OUTPUT_GPIO(config->pin_reset) ||
        !GPIO_IS_VALID_GPIO(config->pin_busy) ||
        !GPIO_IS_VALID_OUTPUT_GPIO(config->pin_mosi) ||
        !GPIO_IS_VALID_OUTPUT_GPIO(config->pin_sclk) ||
        !GPIO_IS_VALID_OUTPUT_GPIO(config->pin_power)) {
        return ESP_ERR_INVALID_ARG;
    }
    auto* epd = new (std::nothrow) note4_epd_t(*config);
    if (epd == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    epd->mutex = xSemaphoreCreateMutex();
    epd->shadow.reset(static_cast<uint8_t*>(
        heap_caps_malloc(NOTE4_EPD_1BPP_FRAME_BYTES, MALLOC_CAP_8BIT)));
    epd->dma_buffer.reset(static_cast<uint8_t*>(heap_caps_malloc(
        kMaxTransferSize, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL)));
    if (epd->mutex == nullptr || !epd->shadow || !epd->dma_buffer) {
        if (epd->mutex != nullptr) vSemaphoreDelete(epd->mutex);
        delete epd;
        return ESP_ERR_NO_MEM;
    }
    std::memset(epd->shadow.get(), 0xFF, NOTE4_EPD_1BPP_FRAME_BYTES);

    gpio_config_t output = {};
    output.pin_bit_mask = (1ULL << config->pin_cs) | (1ULL << config->pin_dc) |
                          (1ULL << config->pin_reset) | (1ULL << config->pin_power);
    output.mode = GPIO_MODE_OUTPUT;
    output.pull_up_en = GPIO_PULLUP_ENABLE;
    esp_err_t err = gpio_config(&output);
    gpio_config_t input = {};
    input.pin_bit_mask = 1ULL << config->pin_busy;
    input.mode = GPIO_MODE_INPUT;
    input.pull_up_en = GPIO_PULLUP_ENABLE;
    if (err == ESP_OK) err = gpio_config(&input);
    if (err == ESP_OK) {
        epd->SetCs(1);
        epd->SetDc(1);
        epd->SetReset(1);
        gpio_hold_dis(config->pin_power);
        err = gpio_set_level(config->pin_power, 0);
        gpio_hold_en(config->pin_power);
    }
    if (err == ESP_OK) err = epd->ConfigureSpi(false);
    if (err != ESP_OK) {
        if (epd->spi != nullptr) spi_bus_remove_device(epd->spi);
        if (epd->owns_bus && epd->bus_initialized) spi_bus_free(config->spi_host);
        vSemaphoreDelete(epd->mutex);
        delete epd;
        return err;
    }
    *out_handle = epd;
    return ESP_OK;
}

extern "C" esp_err_t note4_epd_del(note4_epd_handle_t handle) {
    if (handle == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t result = ESP_OK;
    {
        MutexGuard guard(handle->mutex);
        if (!guard.locked()) {
            return ESP_ERR_TIMEOUT;
        }
        result = handle->PowerOffLocked();
        uint64_t idle_pins = (1ULL << handle->config.pin_cs) |
                             (1ULL << handle->config.pin_dc) |
                             (1ULL << handle->config.pin_reset) |
                             (1ULL << handle->config.pin_busy);
        if (handle->spi != nullptr) {
            const esp_err_t err = spi_bus_remove_device(handle->spi);
            if (result == ESP_OK) result = err;
            handle->spi = nullptr;
        }
        if (handle->owns_bus && handle->bus_initialized) {
            const esp_err_t err = spi_bus_free(handle->config.spi_host);
            if (result == ESP_OK) result = err;
            if (err == ESP_OK) {
                idle_pins |= (1ULL << handle->config.pin_mosi) |
                             (1ULL << handle->config.pin_sclk);
            }
            handle->bus_initialized = false;
        }
        // Released pins must not feed an unpowered panel through its signal lines.
        // Keep a borrowed SPI bus configured for its remaining devices.
        gpio_config_t idle = {};
        idle.pin_bit_mask = idle_pins;
        idle.mode = GPIO_MODE_DISABLE;
        idle.pull_up_en = GPIO_PULLUP_DISABLE;
        idle.pull_down_en = GPIO_PULLDOWN_DISABLE;
        idle.intr_type = GPIO_INTR_DISABLE;
        const esp_err_t gpio_error = gpio_config(&idle);
        if (result == ESP_OK) result = gpio_error;
    }
    vSemaphoreDelete(handle->mutex);
    delete handle;
    return result;
}

extern "C" esp_err_t note4_epd_power_on(note4_epd_handle_t handle) {
    if (handle == nullptr) return ESP_ERR_INVALID_ARG;
    MutexGuard guard(handle->mutex);
    return guard.locked() ? handle->PowerOnLocked() : ESP_ERR_TIMEOUT;
}

extern "C" esp_err_t note4_epd_power_off(note4_epd_handle_t handle) {
    if (handle == nullptr) return ESP_ERR_INVALID_ARG;
    MutexGuard guard(handle->mutex);
    return guard.locked() ? handle->PowerOffLocked() : ESP_ERR_TIMEOUT;
}

extern "C" bool note4_epd_is_powered(note4_epd_handle_t handle) {
    if (handle == nullptr) return false;
    MutexGuard guard(handle->mutex);
    return guard.locked() && handle->powered;
}

extern "C" esp_err_t note4_epd_read_metrics(note4_epd_handle_t handle, note4_epd_metrics_t* metrics) {
    if (handle == nullptr || metrics == nullptr) return ESP_ERR_INVALID_ARG;
    MutexGuard guard(handle->mutex);
    if (!guard.locked()) return ESP_ERR_TIMEOUT;
    *metrics = handle->metrics;
    return ESP_OK;
}

extern "C" esp_err_t note4_epd_last_temperature_c(note4_epd_handle_t handle, int8_t* temp_c) {
    if (handle == nullptr || temp_c == nullptr) return ESP_ERR_INVALID_ARG;
    MutexGuard guard(handle->mutex);
    if (!guard.locked()) return ESP_ERR_TIMEOUT;
    *temp_c = handle->last_temperature_c;
    return ESP_OK;
}

extern "C" esp_err_t note4_epd_copy_shadow(note4_epd_handle_t handle,
                                              size_t offset,
                                              uint8_t* destination,
                                              size_t size) {
    if (handle == nullptr || destination == nullptr || size == 0 ||
        offset > NOTE4_EPD_1BPP_FRAME_BYTES ||
        size > NOTE4_EPD_1BPP_FRAME_BYTES - offset) {
        return ESP_ERR_INVALID_ARG;
    }
    MutexGuard guard(handle->mutex);
    if (!guard.locked()) return ESP_ERR_TIMEOUT;
    if (!handle->shadow_valid) return ESP_ERR_INVALID_STATE;
    std::memcpy(destination, handle->shadow.get() + offset, size);
    return ESP_OK;
}

extern "C" esp_err_t note4_epd_find_dirty_1bpp(
    note4_epd_handle_t handle, const note4_epd_rect_t* rect,
    const uint8_t* pixels, size_t pixels_size, note4_epd_rect_t* dirty) {
    if (dirty == nullptr) return ESP_ERR_INVALID_ARG;
    note4_epd_diff_t result{};
    const esp_err_t err = note4_epd_analyze_1bpp(handle, rect, pixels, pixels_size, &result);
    *dirty = result.dirty;
    return err;
}

extern "C" esp_err_t note4_epd_analyze_1bpp(
    note4_epd_handle_t handle, const note4_epd_rect_t* rect,
    const uint8_t* pixels, size_t pixels_size, note4_epd_diff_t* result) {
    if (result == nullptr) return ESP_ERR_INVALID_ARG;
    const note4_epd_rect_t source = rect != nullptr ? *rect : note4_epd_rect_t{};
    *result = {};
    if (handle == nullptr) return ESP_ERR_INVALID_ARG;
    const esp_err_t err = ValidatePatch(&source, pixels, pixels_size);
    if (err != ESP_OK) return err;
    MutexGuard guard(handle->mutex);
    if (!guard.locked()) return ESP_ERR_TIMEOUT;
    if (!handle->shadow_valid) return ESP_ERR_INVALID_STATE;
    *result = handle->Analyze(source, pixels);
    return ESP_OK;
}

extern "C" esp_err_t note4_epd_refresh_full_1bpp(note4_epd_handle_t handle,
                                                    const uint8_t* framebuffer,
                                                    size_t framebuffer_size) {
    if (handle == nullptr || framebuffer == nullptr ||
        framebuffer_size != NOTE4_EPD_1BPP_FRAME_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }
    MutexGuard guard(handle->mutex);
    if (!guard.locked()) return ESP_ERR_TIMEOUT;
    if (!handle->powered || !handle->controller_ready) return ESP_ERR_INVALID_STATE;
    esp_err_t err = handle->PrepareOtpRefresh();
    if (err == ESP_OK) {
        err = handle->WriteOtpFrame(framebuffer);
    }
    if (err == ESP_OK) {
        std::memcpy(handle->shadow.get(), framebuffer, framebuffer_size);
        handle->shadow_valid = true;
    } else {
        handle->shadow_valid = false;
    }
    return err;
}

extern "C" esp_err_t note4_epd_refresh_partial_1bpp(
    note4_epd_handle_t handle, const note4_epd_rect_t* rect,
    const uint8_t* pixels, size_t pixels_size) {
    if (handle == nullptr) return ESP_ERR_INVALID_ARG;
    const esp_err_t validation = ValidatePatch(rect, pixels, pixels_size);
    if (validation != ESP_OK) return validation;
    const size_t source_stride = static_cast<size_t>((rect->width + 7) / 8);
    MutexGuard guard(handle->mutex);
    if (!guard.locked()) return ESP_ERR_TIMEOUT;
    if (!handle->powered || !handle->controller_ready || !handle->shadow_valid) {
        return ESP_ERR_INVALID_STATE;
    }
    const auto dirty = handle->Analyze(*rect, pixels, false).dirty;
    if (dirty.width == 0) return ESP_OK;

    esp_err_t err = handle->PrepareOtpRefresh();
    if (err != ESP_OK) {
        handle->shadow_valid = false;
        return err;
    }

    const int x0 = dirty.x & ~7;
    const int aligned_x_end =
        std::min(kWidth, (dirty.x + dirty.width + 7) & ~7);
    const int x1 = aligned_x_end - 1;
    const int y0 = dirty.y;
    const int y1 = dirty.y + dirty.height - 1;
    const int output_stride = ((x1 - x0 + 1) / 8) * 2;
    std::array<uint8_t, kNativeStride> line = {};

    err = handle->SendCommand(0x50);
    if (err == ESP_OK) err = handle->SendData(0x77);
    if (err == ESP_OK) err = handle->SendCommand(0xE0);
    if (err == ESP_OK) err = handle->SendData(0x00);
    if (err == ESP_OK) err = handle->SendCommand(0xA5);
    if (err == ESP_OK) err = handle->WaitBusy("partial temperature");
    if (err == ESP_OK) vTaskDelay(pdMS_TO_TICKS(10));
    if (err == ESP_OK) err = handle->SetPartialWindow(x0, y0, x1, y1);
    if (err == ESP_OK) err = handle->SendCommand(0x10);
    if (err == ESP_OK) err = handle->WaitBusy("partial RAM write");

    for (int y = y0; err == ESP_OK && y <= y1; ++y) {
        std::fill_n(line.begin(), output_stride, 0);
        for (int x = x0; x <= x1; ++x) {
            const uint8_t old_pixel = ReadPackedBit(handle->shadow.get(), kBwStride, x, y);
            uint8_t new_pixel = old_pixel;
            if (x >= rect->x && x < rect->x + rect->width) {
                new_pixel = ReadPackedBit(pixels, source_stride, x - rect->x, y - rect->y);
            }
            const uint8_t transition = static_cast<uint8_t>((old_pixel << 1) | new_pixel);
            const int relative_x = x - x0;
            line[static_cast<size_t>(relative_x / 4)] |=
                static_cast<uint8_t>(transition << (6 - (relative_x & 3) * 2));
        }
        err = handle->SendBytes(line.data(), static_cast<size_t>(output_stride), true);
    }
    if (err == ESP_OK) err = handle->TriggerOtpRefresh();
    if (err == ESP_OK) {
        for (int y = dirty.y; y < dirty.y + dirty.height; ++y) {
            for (int x = dirty.x; x < dirty.x + dirty.width; ++x) {
                WritePackedBit(handle->shadow.get(), kBwStride, x, y,
                               ReadPackedBit(pixels, source_stride, x - rect->x, y - rect->y));
            }
        }
    } else {
        // A timeout can leave part of the physical window updated. Refuse any
        // further transition refresh until a full B/W frame re-establishes a
        // trustworthy old-image baseline.
        handle->shadow_valid = false;
    }
    return err;
}

extern "C" esp_err_t note4_epd_read_calibration(note4_epd_handle_t handle,
                                                note4_epd_calibration_t* out) {
    if (!handle || !out)
        return ESP_ERR_INVALID_ARG;
    MutexGuard guard(handle->mutex);
    if (!guard.locked())
        return ESP_ERR_TIMEOUT;
    *out = handle->calibration;
    return ESP_OK;
}

extern "C" esp_err_t note4_epd_set_calibration(note4_epd_handle_t handle,
                                               const note4_epd_calibration_t* calibration) {
    if (!handle || !note4_epd_calibration_validate(calibration))
        return ESP_ERR_INVALID_ARG;
    MutexGuard guard(handle->mutex);
    if (!guard.locked())
        return ESP_ERR_TIMEOUT;
    if (handle->powered)
        return ESP_ERR_INVALID_STATE;
    handle->calibration = *calibration;
    handle->shadow_valid = false;
    return ESP_OK;
}

static esp_err_t RefreshGray(note4_epd_handle_t handle, const uint8_t* framebuffer,
                             size_t framebuffer_size, unsigned bits) {
    if (handle == nullptr || framebuffer == nullptr ||
        framebuffer_size != static_cast<size_t>(kWidth * kHeight * bits / 8)) {
        return ESP_ERR_INVALID_ARG;
    }
    MutexGuard guard(handle->mutex);
    if (!guard.locked()) return ESP_ERR_TIMEOUT;
    if (!handle->powered || !handle->controller_ready) return ESP_ERR_INVALID_STATE;

    esp_err_t err = handle->PrepareOtpRefresh();
    if (err == ESP_OK) {
        err = handle->DisplayOtpWhiteBase();
    }
    const size_t pass_count = bits == 2 ? ssd2683_waveform::kVendorGray4RenderPassCount
                                        : ssd2683_waveform::kVendorGray16RenderPassCount;
    bool session_open = false;
    for (size_t pass = 0; err == ESP_OK && pass < pass_count; ++pass) {
        const auto waveform =
            bits == 2 ? ssd2683_waveform::MakeGray4Waveform(handle->calibration, pass)
                      : ssd2683_waveform::MakeGray16Waveform(handle->calibration, pass);
        if (!session_open) {
            err = handle->InitExternalWaveform(waveform.data(), waveform.size());
            session_open = err == ESP_OK;
        } else {
            err = handle->LoadExternalWaveform(waveform.data(), waveform.size());
        }
        if (err == ESP_OK)
            err = handle->WriteGrayPass(static_cast<int>(pass), framebuffer, bits);
        if (err == ESP_OK) err = handle->TriggerExternalBatch(pass == 0);
    }
    if (err == ESP_OK && session_open && handle->internal_power_on) {
        err = handle->SendCommand(0x02);
        if (err == ESP_OK) err = handle->SendData(0x00);
        if (err == ESP_OK) err = handle->WaitBusy("4bpp internal power off");
        handle->internal_power_on = false;
    }
    if (err == ESP_OK) err = handle->RestoreOtp();
    if (err != ESP_OK) {
        // A failed gray pass may still be BUSY. Leave recovery to external
        // rail-off, without power-off commands or OTP writes to the controller.
        handle->controller_ready = false;
        handle->internal_power_on = false;
    }
    handle->shadow_valid = false;
    return err;
}
extern "C" esp_err_t note4_epd_refresh_full_4bpp(note4_epd_handle_t handle,
                                                 const uint8_t* framebuffer, size_t size) {
    return RefreshGray(handle, framebuffer, size, 4);
}
extern "C" esp_err_t note4_epd_refresh_full_2bpp(note4_epd_handle_t handle,
                                                 const uint8_t* framebuffer, size_t size) {
    return RefreshGray(handle, framebuffer, size, 2);
}
