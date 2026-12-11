#include "dock_voice.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/esp32_s3_touch_amoled_2_16.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

enum {
    SAMPLE_RATE = 16000,
    FRAMES_PER_READ = SAMPLE_RATE / 50,
    MAX_SAMPLES = SAMPLE_RATE * DOCK_VOICE_MAX_SECONDS,
};

typedef enum { IDLE, RECORDING, STOPPING, CANCELLED, UPLOAD, RECEIVED, DELIVERY_FAILED, FAILED } capture_state_t;
static atomic_int capture_state;
static atomic_uint recorded_samples;
static dock_session_row_t target;
static i2s_chan_handle_t input_channel;
static const audio_codec_if_t *microphone;

static esp_err_t open_microphone(void)
{
    if (!input_channel) {
        // 只分配麦克风 RX。启动时固定采样格式，避免录音时重新分配 DMA。
        i2s_chan_config_t channel_config = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_BSP_I2S_NUM, I2S_ROLE_MASTER);
        channel_config.dma_desc_num = 4;
        channel_config.dma_frame_num = FRAMES_PER_READ / 2;
        const i2s_std_config_t input_config = {
            .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
            .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = {
                .mclk = BSP_I2S_MCLK, .bclk = BSP_I2S_SCLK, .ws = BSP_I2S_LCLK,
                .dout = I2S_GPIO_UNUSED, .din = BSP_I2S_DSIN,
            },
        };
        i2s_chan_handle_t channel = NULL;
        esp_err_t err = i2s_new_channel(&channel_config, NULL, &channel);
        if (err != ESP_OK) return err;
        err = i2s_channel_init_std_mode(channel, &input_config);
        if (err != ESP_OK) {
            i2s_del_channel(channel);
            return err;
        }
        audio_codec_i2c_cfg_t i2c = {
            .port = BSP_I2C_NUM, .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = bsp_i2c_get_handle(),
        };
        const audio_codec_ctrl_if_t *control = i2c.bus_handle ? audio_codec_new_i2c_ctrl(&i2c) : NULL;
        if (control) {
            es7210_codec_cfg_t codec = {.ctrl_if = control};
            microphone = es7210_codec_new(&codec);
        }
        if (!microphone) {
            if (control) audio_codec_delete_ctrl_if(control);
            i2s_del_channel(channel);
            return ESP_FAIL;
        }
        input_channel = channel;
    }

    esp_err_t err = i2s_channel_enable(input_channel);
    if (err != ESP_OK) return err;
    esp_codec_dev_sample_info_t format = {
        .bits_per_sample = 16, .channel = 2, .sample_rate = SAMPLE_RATE,
    };
    if (microphone->set_fs(microphone, &format) || microphone->enable(microphone, true)) {
        microphone->enable(microphone, false);
        i2s_channel_disable(input_channel);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static const uint16_t ima_steps[] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31,
    34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143,
    157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
    724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024,
    3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

static uint8_t ima_encode(int sample, int *predictor, int *index)
{
    static const int8_t adjustment[] = {-1, -1, -1, -1, 2, 4, 6, 8};
    int step = ima_steps[*index];
    int delta = sample - *predictor;
    const bool negative = delta < 0;
    if (negative) delta = -delta;

    uint8_t magnitude = 0;
    int change = step >> 3;
    for (unsigned bit = 4; bit; bit >>= 1, step >>= 1) {
        if (delta >= step) {
            magnitude |= bit;
            delta -= step;
            change += step;
        }
    }
    const int predicted = *predictor + (negative ? -change : change);
    *predictor = predicted < INT16_MIN ? INT16_MIN : predicted > INT16_MAX ? INT16_MAX : predicted;
    const int next = *index + adjustment[magnitude];
    *index = next < 0 ? 0 : next > 88 ? 88 : next;
    return magnitude | (negative ? 8 : 0);
}

static void record_voice(void *arg)
{
    uint8_t *audio = heap_caps_malloc(MAX_SAMPLES / 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t used = 0;
    int predictor = 0;
    int step_index = 0;
    bool ok = audio != NULL;
    bool streaming = false;
    if (ok && atomic_load(&capture_state) == RECORDING) {
        const esp_err_t error = open_microphone();
        ok = error == ESP_OK;
        if (!ok) ESP_LOGW("dock_voice", "Microphone start failed: %s", esp_err_to_name(error));
        if (ok) {
            streaming = atomic_load(&capture_state) == RECORDING && dock_ble_begin_voice(&target, audio);
            int16_t stereo[FRAMES_PER_READ * 2];
            while (streaming && atomic_load(&capture_state) == RECORDING && used < MAX_SAMPLES &&
                   dock_ble_voice_status() == DOCK_VOICE_SENDING) {
                size_t bytes_read = 0;
                if (i2s_channel_read(input_channel, stereo, sizeof(stereo), &bytes_read, 1000) != ESP_OK ||
                    bytes_read != sizeof(stereo)) {
                    ok = false;
                    break;
                }
                for (unsigned i = 0; i < FRAMES_PER_READ; i += 2) {
                    const int low = ((int32_t)stereo[2 * i] + stereo[2 * i + 1]) / 2;
                    const int high = ((int32_t)stereo[2 * i + 2] + stereo[2 * i + 3]) / 2;
                    const uint8_t first = ima_encode(low, &predictor, &step_index);
                    const uint8_t second = ima_encode(high, &predictor, &step_index);
                    audio[used / 2] = first | (second << 4);
                    used += 2;
                }
                atomic_store(&recorded_samples, used);
                dock_ble_update_voice(used / 2, DOCK_VOICE_MORE);
            }
            microphone->enable(microphone, false);
            i2s_channel_disable(input_channel);
        }
    }

    if (used == MAX_SAMPLES) {
        while (atomic_load(&capture_state) == RECORDING && dock_ble_voice_status() == DOCK_VOICE_SENDING) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    const int action = atomic_load(&capture_state);
    const bool commit = ok && used && action == STOPPING;
    if (streaming) {
        if (commit) atomic_store(&capture_state, UPLOAD);
        dock_ble_update_voice(used / 2, commit ? DOCK_VOICE_COMPLETE : DOCK_VOICE_CANCEL);
        while (dock_ble_voice_status() == DOCK_VOICE_SENDING) vTaskDelay(pdMS_TO_TICKS(20));
    }
    free(audio);
    if (commit && streaming) {
        atomic_store(&capture_state, dock_ble_voice_status() == DOCK_VOICE_RECEIVED ? RECEIVED : DELIVERY_FAILED);
    } else {
        atomic_store(&capture_state, action == CANCELLED ? IDLE : streaming ? DELIVERY_FAILED : FAILED);
    }
    vTaskDelete(NULL);
}

bool dock_voice_start(const dock_session_row_t *thread)
{
    static const uint8_t empty_id[DOCK_THREAD_ID_BYTES];
    if (!thread || !thread->source_id || !memcmp(thread->thread_id, empty_id, sizeof(empty_id))) return false;
    const int current = atomic_load(&capture_state);
    if (current == RECORDING || current == STOPPING || current == CANCELLED || current == UPLOAD) return false;
    target = *thread;
    atomic_store(&recorded_samples, 0);
    atomic_store(&capture_state, RECORDING);
    if (xTaskCreate(record_voice, "dock_voice", 6144, NULL, 4, NULL) == pdPASS) return true;
    atomic_store(&capture_state, FAILED);
    return false;
}

void dock_voice_stop(bool send)
{
    int expected = RECORDING;
    if (send && atomic_load(&capture_state) == RECORDING) dock_ble_mark_voice_released();
    atomic_compare_exchange_strong(&capture_state, &expected, send ? STOPPING : CANCELLED);
}

int32_t dock_voice_remaining_ms(void)
{
    if (atomic_load(&capture_state) != RECORDING) return -1;
    const unsigned remaining = MAX_SAMPLES - atomic_load(&recorded_samples);
    return (remaining * 1000U + SAMPLE_RATE - 1) / SAMPLE_RATE;
}

const char *dock_voice_message(void)
{
    switch (atomic_load(&capture_state)) {
    case RECORDING:
        return atomic_load(&recorded_samples) == MAX_SAMPLES ? "Limit reached. Release K3 to send." :
                                                              "Recording... Release K3 to send.";
    case STOPPING:
        return "Preparing audio...";
    case FAILED:
        return "Could not record or send audio";
    case UPLOAD:
        return "Finishing upload...";
    case RECEIVED:
        return "Server received audio. Hold K3 to record again.";
    case DELIVERY_FAILED:
        return "Audio delivery failed. Hold K3 to try again.";
    default:
        break;
    }
    return "Hold K3 to record";
}
