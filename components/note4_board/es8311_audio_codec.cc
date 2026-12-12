#include "es8311_audio_codec.h"

#include "note4_log_event.h"

#include "i2c_bus_lock.h"

#define TAG "Es8311AudioCodec"

Es8311AudioCodec::Es8311AudioCodec(void* i2c_master_handle, i2c_port_t i2c_port, int input_sample_rate, int output_sample_rate,
    gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din,
    gpio_num_t pa_pin, uint8_t es8311_addr, bool use_mclk, bool pa_inverted) {
    duplex_ = true;
    input_reference_ = false;
    input_channels_ = 1;
    input_sample_rate_ = input_sample_rate;
    output_sample_rate_ = output_sample_rate;
    pa_pin_ = pa_pin;
    pa_inverted_ = pa_inverted;
    input_gain_ = 30;

    if (input_sample_rate_ != output_sample_rate_) {
        NOTE4_LOGE(TAG, "sample_rate_mismatch", "in=%d out=%d", input_sample_rate_, output_sample_rate_);
        return;
    }
    if (!CreateDuplexChannels(mclk, bclk, ws, dout, din)) {
        return;
    }

    // Initialize the data, control and GPIO interfaces.
    audio_codec_i2s_cfg_t i2s_cfg = {};
    i2s_cfg.port = I2S_NUM_0;
    i2s_cfg.rx_handle = rx_handle_;
    i2s_cfg.tx_handle = tx_handle_;
    data_if_ = audio_codec_new_i2s_data(&i2s_cfg);
    if (data_if_ == nullptr) {
        NOTE4_LOGE(TAG, "i2s_data_init_failed", "");
        return;
    }

    // Output
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = i2c_port,
        .addr = es8311_addr,
        .bus_handle = i2c_master_handle,
    };
    ScopedI2cBusLock bus_lock("Es8311AudioCodec::Es8311AudioCodec");
    if (!bus_lock.locked()) {
        NOTE4_LOGE(TAG, "i2c_lock_failed", "error=%s",
                   note4::log::Token(esp_err_to_name(bus_lock.status())).c_str());
        return;
    }
    ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (ctrl_if_ == nullptr) {
        NOTE4_LOGE(TAG, "i2c_ctrl_init_failed", "");
        return;
    }

    gpio_if_ = audio_codec_new_gpio();
    if (gpio_if_ == nullptr) {
        NOTE4_LOGE(TAG, "gpio_init_failed", "");
        return;
    }

    es8311_codec_cfg_t es8311_cfg = {};
    es8311_cfg.ctrl_if = ctrl_if_;
    es8311_cfg.gpio_if = gpio_if_;
    es8311_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH;
    es8311_cfg.pa_pin = pa_pin;
    es8311_cfg.use_mclk = use_mclk;
    es8311_cfg.hw_gain.pa_voltage = 5.0;
    es8311_cfg.hw_gain.codec_dac_voltage = 3.3;
    es8311_cfg.pa_reverted = pa_inverted_;
    codec_if_ = es8311_codec_new(&es8311_cfg);

    if (codec_if_ == nullptr) {
        NOTE4_LOGE(TAG, "codec_init_failed", "");
    } else {
        NOTE4_LOGI(TAG, "codec_ready", "");
    }
}

Es8311AudioCodec::~Es8311AudioCodec() {
    ScopedI2cBusLock bus_lock("Es8311AudioCodec::~Es8311AudioCodec");
    if (dev_ != nullptr) {
        esp_err_t err = esp_codec_dev_close(dev_);
        if (err != ESP_OK) {
            NOTE4_LOGW(TAG, "codec_close_failed", "error=%s",
                       note4::log::Token(esp_err_to_name(err)).c_str());
        }
        esp_codec_dev_delete(dev_);
        dev_ = nullptr;
    }
    if (pa_pin_ != GPIO_NUM_NC) {
        gpio_hold_dis(pa_pin_);
        gpio_set_level(pa_pin_, pa_inverted_ ? 1 : 0);
        gpio_hold_en(pa_pin_);
    }

    audio_codec_delete_codec_if(codec_if_);
    audio_codec_delete_ctrl_if(ctrl_if_);
    audio_codec_delete_gpio_if(gpio_if_);
    audio_codec_delete_data_if(data_if_);
}

bool Es8311AudioCodec::UpdateDeviceState() {
    ScopedI2cBusLock bus_lock("Es8311AudioCodec::UpdateDeviceState");
    if (!bus_lock.locked()) {
        NOTE4_LOGW(TAG, "i2c_lock_failed", "error=%s",
                   note4::log::Token(esp_err_to_name(bus_lock.status())).c_str());
        return false;
    }
    bool ok = true;
    if ((input_enabled_ || output_enabled_) && dev_ == nullptr) {
        esp_codec_dev_cfg_t dev_cfg = {
            .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
            .codec_if = codec_if_,
            .data_if = data_if_,
        };
        dev_ = esp_codec_dev_new(&dev_cfg);
        if (dev_ == nullptr) {
            NOTE4_LOGE(TAG, "codec_dev_new_failed", "");
            return false;
        }

        esp_codec_dev_sample_info_t fs = {
            .bits_per_sample = 16,
            .channel = 1,
            .channel_mask = 0,
            .sample_rate = (uint32_t)input_sample_rate_,
            .mclk_multiple = 0,
        };
        esp_err_t err = esp_codec_dev_open(dev_, &fs);
        if (err != ESP_OK) {
            NOTE4_LOGW(TAG, "codec_open_failed", "error=%s",
                       note4::log::Token(esp_err_to_name(err)).c_str());
            esp_codec_dev_delete(dev_);
            dev_ = nullptr;
            return false;
        }
        err = esp_codec_dev_set_in_gain(dev_, input_gain_);
        if (err != ESP_OK) {
            NOTE4_LOGW(TAG, "gain_set_failed", "error=%s",
                       note4::log::Token(esp_err_to_name(err)).c_str());
            ok = false;
        }
        err = esp_codec_dev_set_out_vol(dev_, output_volume_);
        if (err != ESP_OK) {
            NOTE4_LOGW(TAG, "volume_set_failed", "volume=%d error=%s", output_volume_,
                       note4::log::Token(esp_err_to_name(err)).c_str());
            ok = false;
        }
    } else if (!input_enabled_ && !output_enabled_ && dev_ != nullptr) {
        esp_err_t err = esp_codec_dev_close(dev_);
        if (err != ESP_OK) {
            NOTE4_LOGW(TAG, "codec_close_failed", "error=%s",
                       note4::log::Token(esp_err_to_name(err)).c_str());
        }
        esp_codec_dev_delete(dev_);
        dev_ = nullptr;
    }
    if (pa_pin_ != GPIO_NUM_NC) {
        int level = output_enabled_ ? 1 : 0;
        gpio_hold_dis(pa_pin_);
        gpio_set_level(pa_pin_, pa_inverted_ ? !level : level);
        gpio_hold_en(pa_pin_);
    }
    return ok;
}

bool Es8311AudioCodec::CreateDuplexChannels(gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din) {
    if (input_sample_rate_ != output_sample_rate_) {
        NOTE4_LOGE(TAG, "sample_rate_mismatch", "in=%d out=%d", input_sample_rate_, output_sample_rate_);
        return false;
    }

    i2s_chan_config_t chan_cfg = {};
    chan_cfg.id = I2S_NUM_0;
    chan_cfg.role = I2S_ROLE_MASTER;
    chan_cfg.dma_desc_num = AUDIO_CODEC_DMA_DESC_NUM;
    chan_cfg.dma_frame_num = AUDIO_CODEC_DMA_FRAME_NUM;
    chan_cfg.auto_clear_after_cb = true;
    chan_cfg.auto_clear_before_cb = false;
    chan_cfg.intr_priority = 0;
    esp_err_t err = i2s_new_channel(&chan_cfg, &tx_handle_, &rx_handle_);
    if (err != ESP_OK) {
        NOTE4_LOGE(TAG, "i2s_new_channel_failed", "error=%s",
                   note4::log::Token(esp_err_to_name(err)).c_str());
        return false;
    }

    i2s_std_config_t std_cfg = {};
    std_cfg.clk_cfg.sample_rate_hz =
        static_cast<uint32_t>(output_sample_rate_);
    std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    std_cfg.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_16BIT;
    std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO;
    std_cfg.slot_cfg.slot_mode = I2S_SLOT_MODE_STEREO;
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    std_cfg.slot_cfg.ws_width = I2S_DATA_BIT_WIDTH_16BIT;
    std_cfg.slot_cfg.ws_pol = false;
    std_cfg.slot_cfg.bit_shift = true;
    std_cfg.gpio_cfg.mclk = mclk;
    std_cfg.gpio_cfg.bclk = bclk;
    std_cfg.gpio_cfg.ws = ws;
    std_cfg.gpio_cfg.dout = dout;
    std_cfg.gpio_cfg.din = din;

    err = i2s_channel_init_std_mode(tx_handle_, &std_cfg);
    if (err != ESP_OK) {
        NOTE4_LOGE(TAG, "i2s_tx_init_failed", "error=%s",
                   note4::log::Token(esp_err_to_name(err)).c_str());
        i2s_del_channel(tx_handle_);
        i2s_del_channel(rx_handle_);
        tx_handle_ = nullptr;
        rx_handle_ = nullptr;
        return false;
    }
    err = i2s_channel_init_std_mode(rx_handle_, &std_cfg);
    if (err != ESP_OK) {
        NOTE4_LOGE(TAG, "i2s_rx_init_failed", "error=%s",
                   note4::log::Token(esp_err_to_name(err)).c_str());
        i2s_del_channel(tx_handle_);
        i2s_del_channel(rx_handle_);
        tx_handle_ = nullptr;
        rx_handle_ = nullptr;
        return false;
    }
    NOTE4_LOGI(TAG, "duplex_ready", "");
    return true;
}

void Es8311AudioCodec::SetOutputVolume(int volume) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (volume < 0) {
        volume = 0;
    } else if (volume > 100) {
        volume = 100;
    }
    AudioCodec::SetOutputVolume(volume);
    if (dev_ != nullptr && output_enabled_) {
        ScopedI2cBusLock bus_lock("Es8311AudioCodec::SetOutputVolume");
        if (!bus_lock.locked()) {
            NOTE4_LOGW(TAG, "i2c_lock_failed", "error=%s",
                       note4::log::Token(esp_err_to_name(bus_lock.status())).c_str());
            return;
        }
        esp_err_t err = esp_codec_dev_set_out_vol(dev_, volume);
        if (err != ESP_OK) {
            NOTE4_LOGW(TAG, "volume_set_failed", "volume=%d error=%s", volume,
                       note4::log::Token(esp_err_to_name(err)).c_str());
        }
    }
}

void Es8311AudioCodec::EnableInput(bool enable) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (codec_if_ == nullptr) {
        return;
    }
    if (enable == input_enabled_) {
        return;
    }
    AudioCodec::EnableInput(enable);
    UpdateDeviceState();
}

void Es8311AudioCodec::EnableOutput(bool enable) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (codec_if_ == nullptr) {
        return;
    }
    if (enable == output_enabled_) {
        return;
    }
    AudioCodec::EnableOutput(enable);
    UpdateDeviceState();
}

int Es8311AudioCodec::Read(int16_t* dest, int samples) {
    if (!input_enabled_ || dev_ == nullptr) {
        return 0;
    }
    if (esp_codec_dev_read(dev_, (void*)dest, samples * sizeof(int16_t)) != ESP_OK) {
        return 0;
    }
    return samples;
}

int Es8311AudioCodec::Write(const int16_t* data, int samples) {
    if (!output_enabled_ || dev_ == nullptr) {
        return 0;
    }
    if (esp_codec_dev_write(dev_, (void*)data, samples * sizeof(int16_t)) != ESP_OK) {
        return 0;
    }
    return samples;
}
