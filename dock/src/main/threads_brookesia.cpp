#include "threads_brookesia.hpp"
#include <array>
#include "bluetooth_view.h"
#include "dock_ble.h"
#include "dock_voice.h"
#include "driver/gpio.h"
#include "esp_brookesia.hpp"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "threads_app.h"
#include "ui.h"

namespace {

constexpr unsigned icon_size = 112;

struct Key {
    gpio_num_t pin;
    bool sampled = false;
    bool pressed = false;
    uint32_t changed_at = 0;

    void reset()
    {
        sampled = pressed = gpio_get_level(pin) == 0;
        changed_at = lv_tick_get();
    }

    bool update()
    {
        const bool low = gpio_get_level(pin) == 0;
        if (low != sampled) {
            sampled = low;
            changed_at = lv_tick_get();
        }
        if (sampled == pressed || lv_tick_elaps(changed_at) < 25) return false;
        pressed = sampled;
        return true;
    }
};

constexpr auto make_icon()
{
    std::array<uint32_t, icon_size * icon_size> pixels{};
    for (unsigned y = 0; y < icon_size; ++y) {
        for (unsigned x = 0; x < icon_size; ++x) {
            const unsigned dx = x < 17 ? 17 - x : x > 94 ? x - 94 : 0;
            const unsigned dy = y < 17 ? 17 - y : y > 94 ? y - 94 : 0;
            if (dx * dx + dy * dy > 17 * 17) continue;
            const bool glyph = y >= 30 && y < 82 && (y - 30) % 20 < 7 &&
                               ((x >= 24 && x < 31) || (x >= 42 && x < 88 - 4 * ((y - 30) / 20)));
            pixels[y * icon_size + x] = glyph ? 0xff83dfc5 : 0xff264b47;
        }
    }
    return pixels;
}

constexpr auto icon_pixels = make_icon();
const lv_image_dsc_t icon = [] {
    lv_image_dsc_t image{};
    image.header.magic = LV_IMAGE_HEADER_MAGIC;
    image.header.cf = LV_COLOR_FORMAT_ARGB8888;
    image.header.w = icon_size;
    image.header.h = icon_size;
    image.header.stride = icon_size * sizeof(uint32_t);
    image.data_size = sizeof(icon_pixels);
    image.data = reinterpret_cast<const uint8_t *>(icon_pixels.data());
    return image;
}();

class ThreadsApp final : public esp_brookesia::systems::phone::App {
public:
    ThreadsApp() : App(SQUIRE_DOCK_NAME, &icon, true, false, false) {}

    bool run() override
    {
        if (!threads_view_) {
            threads_view_ = static_cast<threads_view_t *>(
                heap_caps_calloc(1, sizeof(threads_view_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (!threads_view_) {
                ESP_LOGE("dock", "Could not allocate the combined session view");
                return false;
            }
        }
        lv_obj_t *screen = lv_screen_active();
        dock_ui_background(screen);
        home_ = dock_ui_block(screen, 0, 0, 480, 480, 0, DOCK_BG);
        sessions_ = dock_ui_block(screen, 0, 0, 480, 480, 0, DOCK_BG);
        bluetooth_ = dock_ui_block(screen, 0, 0, 480, 480, 0, DOCK_BG);
        detail_ = dock_ui_block(screen, 0, 0, 480, 480, 0, DOCK_BG);
        lv_obj_add_flag(sessions_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(bluetooth_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(detail_, LV_OBJ_FLAG_HIDDEN);
        current_ = home_;

        const auto back = [](lv_event_t *event) {
            auto *app = static_cast<ThreadsApp *>(lv_event_get_user_data(event));
            app->back();
        };
        home_status_ = squire_home_build(home_, back, [](lv_event_t *event) {
            auto *app = static_cast<ThreadsApp *>(lv_event_get_user_data(event));
            app->show_page(app->sessions_);
        }, [](lv_event_t *event) {
            auto *app = static_cast<ThreadsApp *>(lv_event_get_user_data(event));
            app->show_page(app->bluetooth_);
        }, this, &sessions_status_);
        threads_app_build(threads_view_, sessions_);
        threads_detail_build(&detail_view_, detail_);
        voice_message_ = nullptr;
        bluetooth_view_build(&bluetooth_view_, bluetooth_);
        enable_swipe_back(sessions_);
        enable_swipe_back(bluetooth_);
        enable_swipe_back(detail_);
        swipe_image_ = lv_image_create(screen);
        lv_obj_remove_flag(swipe_image_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(swipe_image_, LV_OBJ_FLAG_HIDDEN);
        swipe_shield_ = dock_ui_block(screen, 0, 0, 480, 480, 0, DOCK_BG);
        lv_obj_set_style_bg_opa(swipe_shield_, LV_OPA_TRANSP, 0);
        lv_obj_add_flag(swipe_shield_, LV_OBJ_FLAG_HIDDEN | LV_OBJ_FLAG_CLICKABLE);
        refresh();
        bluetooth_timer_ = lv_timer_create([](lv_timer_t *timer) {
            auto *app = static_cast<ThreadsApp *>(lv_timer_get_user_data(timer));
            app->refresh();
        }, 250, this);
        start_keys();
        dock_ble_set_reconnect_enabled(true);
        ESP_LOGI("dock", SQUIRE_DOCK_NAME " opened from Brookesia");
        return true;
    }

    bool back() override
    {
        if (swiping_) return true;
        if (current_ && current_ == bluetooth_ && bluetooth_view_dismiss_forget(&bluetooth_view_)) return true;
        if (current_ == detail_ && voice_engaged_ && dock_ble_voice_decide(false)) {
            refresh_voice();
            return true;
        }
        if (current_ != home_) {
            show_page(parent_page());
            return true;
        }
        return notifyCoreClosed();
    }

    bool pause() override
    {
        dock_voice_stop(false);
        dock_ble_voice_leave_review();
        dock_ble_set_reconnect_enabled(false);
        cancel_swipe();
        threads_app_set_visible(threads_view_, false);
        if (bluetooth_timer_) lv_timer_pause(bluetooth_timer_);
        if (keys_timer_) lv_timer_pause(keys_timer_);
        return true;
    }

    bool resume() override
    {
        dock_ble_set_reconnect_enabled(true);
        threads_app_set_visible(threads_view_, current_ == sessions_);
        refresh();
        if (bluetooth_timer_) lv_timer_resume(bluetooth_timer_);
        if (keys_timer_) {
            back_key_.reset();
            confirm_key_.reset();
            lv_timer_resume(keys_timer_);
        }
        return true;
    }

    bool close() override
    {
        dock_voice_stop(false);
        dock_ble_voice_leave_review();
        if (detail_ && current_ == detail_) set_detail_pane(DOCK_PANE_UNZOOM);
        dock_ble_set_reconnect_enabled(false);
        cancel_swipe();
        if (sessions_) threads_app_set_visible(threads_view_, false);
        if (bluetooth_timer_) lv_timer_delete(bluetooth_timer_);
        if (keys_timer_) lv_timer_delete(keys_timer_);
        bluetooth_timer_ = nullptr;
        keys_timer_ = nullptr;
        home_ = nullptr;
        sessions_ = nullptr;
        bluetooth_ = nullptr;
        detail_ = nullptr;
        current_ = nullptr;
        swipe_image_ = nullptr;
        swipe_shield_ = nullptr;
        home_status_ = nullptr;
        sessions_status_ = nullptr;
        return true;
    }

private:
    void start_keys()
    {
        const gpio_config_t config = {
            .pin_bit_mask = (1ULL << GPIO_NUM_0) | (1ULL << GPIO_NUM_18),
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        if (gpio_config(&config) != ESP_OK) {
            ESP_LOGW("dock", "Could not initialize the Squire Dock keys");
            return;
        }
        back_key_.reset();
        confirm_key_.reset();
        // 在 LVGL 任务中消抖和切页，避免在 GPIO 回调中操作界面。
        keys_timer_ = lv_timer_create([](lv_timer_t *timer) {
            auto *app = static_cast<ThreadsApp *>(lv_timer_get_user_data(timer));
            const bool back = app->back_key_.update() && app->back_key_.pressed;
            const bool confirm_changed = app->confirm_key_.update();
            if (app->swiping_) return;
            if (back) {
                app->back();
            } else if (confirm_changed && app->current_ == app->detail_) {
                if (app->confirm_key_.pressed) {
                    const auto status = dock_ble_voice_review_status();
                    if (status == DOCK_REVIEW_READY) {
                        if (app->voice_engaged_ && app->threads_view_->voice_review.status == DOCK_REVIEW_READY)
                            dock_ble_voice_decide(true);
                    } else if (status != DOCK_REVIEW_WAITING && status != DOCK_REVIEW_SUBMITTING) {
                        if (app->threads_view_->snapshot.online && dock_voice_start(&app->detail_target_)) {
                            app->voice_engaged_ = true;
                            app->threads_view_->voice_review.revision = UINT32_MAX;
                        } else if (!app->voice_engaged_) {
                            app->show_voice_message("Recording unavailable");
                        }
                    }
                } else if (app->voice_engaged_) {
                    dock_voice_stop(true);
                }
            } else if (confirm_changed && app->confirm_key_.pressed && app->current_ == app->sessions_) {
                const dock_session_row_t *row = threads_app_selected(app->threads_view_);
                if (!row) return;
                app->detail_target_ = *row;
                app->voice_engaged_ = false;
                threads_detail_show(&app->detail_view_, row,
                    dock_sessions_source_name(&app->threads_view_->snapshot, row->source_id));
                threads_detail_voice_progress(&app->detail_view_, -1);
                threads_detail_voice_review(&app->detail_view_, nullptr);
                app->show_voice_message("Hold K3 to record");
                app->show_page(app->detail_);
            }
            app->refresh_voice();
        }, 15, this);
    }

    lv_obj_t *parent_page() const
    {
        return current_ == detail_ ? sessions_ : home_;
    }

    void enable_swipe_back(lv_obj_t *page)
    {
        // 接收空白区域的触摸，并在当前子页处理从列表及按钮冒泡的手势。
        lv_obj_add_flag(page, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(page, LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_add_event_cb(page, [](lv_event_t *event) {
            auto *app = static_cast<ThreadsApp *>(lv_event_get_user_data(event));
            auto *input = static_cast<lv_indev_t *>(lv_event_get_param(event));
            if (!input || lv_event_get_current_target_obj(event) != app->current_) return;
            const lv_dir_t direction = lv_indev_get_gesture_dir(input);
            if (direction == LV_DIR_LEFT || direction == LV_DIR_RIGHT) {
                lv_indev_wait_release(input);
                app->swipe_back(direction);
            }
        }, LV_EVENT_GESTURE, this);
    }

    static void move_page(void *page, int32_t x)
    {
        lv_obj_set_x(static_cast<lv_obj_t *>(page), x);
    }

    void swipe_back(lv_dir_t direction)
    {
        if (swiping_) return;
        if (current_ == bluetooth_ && bluetooth_view_dismiss_forget(&bluetooth_view_)) return;
        if (current_ == detail_) {
            dock_voice_stop(false);
            dock_ble_voice_leave_review();
        }

        swiping_ = true;
        // 动画每帧移动已经绘制好的页面，避免重复绘制列表文字。
        swipe_target_ = current_;
        swipe_snapshot_ = lv_snapshot_take(current_, LV_COLOR_FORMAT_RGB565);
        if (swipe_snapshot_) {
            swipe_target_ = swipe_image_;
            lv_image_set_src(swipe_image_, swipe_snapshot_);
            lv_obj_set_pos(swipe_image_, 0, 0);
            lv_obj_remove_flag(swipe_image_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(current_, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_remove_flag(parent_page(), LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(swipe_shield_, LV_OBJ_FLAG_HIDDEN);
        const int32_t width = lv_obj_get_width(current_);
        lv_anim_t slide;
        lv_anim_init(&slide);
        lv_anim_set_var(&slide, swipe_target_);
        lv_anim_set_exec_cb(&slide, move_page);
        lv_anim_set_values(&slide, 0, direction == LV_DIR_LEFT ? -width : width);
        lv_anim_set_duration(&slide, 240);
        lv_anim_set_path_cb(&slide, lv_anim_path_ease_out);
        lv_anim_set_user_data(&slide, this);
        lv_anim_set_completed_cb(&slide, [](lv_anim_t *animation) {
            auto *app = static_cast<ThreadsApp *>(lv_anim_get_user_data(animation));
            app->finish_swipe();
        });
        if (!lv_anim_start(&slide)) finish_swipe();
    }

    void finish_swipe()
    {
        show_page(parent_page());
        release_swipe();
    }

    void cancel_swipe()
    {
        if (!swiping_) return;
        lv_anim_delete(swipe_target_, move_page);
        lv_obj_add_flag(parent_page(), LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(current_, LV_OBJ_FLAG_HIDDEN);
        release_swipe();
    }

    void release_swipe()
    {
        lv_obj_set_x(swipe_target_, 0);
        if (swipe_snapshot_) {
            lv_obj_add_flag(swipe_image_, LV_OBJ_FLAG_HIDDEN);
            lv_image_set_src(swipe_image_, nullptr);
            lv_image_cache_drop(swipe_snapshot_);
            lv_draw_buf_destroy(swipe_snapshot_);
            swipe_snapshot_ = nullptr;
        }
        lv_obj_add_flag(swipe_shield_, LV_OBJ_FLAG_HIDDEN);
        swipe_target_ = nullptr;
        swiping_ = false;
    }

    void show_page(lv_obj_t *page)
    {
        if (current_ == detail_ && page != detail_) {
            dock_voice_stop(false);
            dock_ble_voice_leave_review();
            set_detail_pane(DOCK_PANE_UNZOOM);
        } else if (current_ != detail_ && page == detail_) {
            set_detail_pane(DOCK_PANE_ZOOM);
        }
        lv_obj_add_flag(current_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(page, LV_OBJ_FLAG_HIDDEN);
        current_ = page;
        threads_app_set_visible(threads_view_, page == sessions_);
        refresh();
    }

    void set_detail_pane(dock_pane_action_t action)
    {
        dock_ble_locate_thread(detail_target_.thread_id, detail_target_.source_id, action);
    }

    void refresh()
    {
        bluetooth_view_update(&bluetooth_view_, home_status_);
        threads_app_refresh(threads_view_, sessions_status_);
        refresh_voice();
    }

    void show_voice_message(const char *message)
    {
        if (voice_message_ == message) return;
        voice_message_ = message;
        lv_label_set_text(detail_view_.voice, message);
    }

    void refresh_voice()
    {
        if (detail_ && current_ == detail_ && voice_engaged_) {
            const int32_t remaining = dock_voice_remaining_ms();
            const auto status = dock_ble_voice_review_status();
            threads_detail_voice_progress(&detail_view_, remaining);
            auto &review = threads_view_->voice_review;
            if (dock_ble_read_voice_review(&review, review.revision)) {
                threads_detail_voice_review(&detail_view_, review.status == DOCK_REVIEW_READY ? review.text : nullptr);
            }
            const char *message = nullptr;
            switch (status) {
            case DOCK_REVIEW_WAITING: message = "Transcribing... K2 Cancel"; break;
            case DOCK_REVIEW_SUBMITTING: message = "Sending to Codex..."; break;
            case DOCK_REVIEW_CANCELLED: message = "Cancelled. Hold K3 to record again."; break;
            case DOCK_REVIEW_NO_SPEECH: message = "No speech detected. Hold K3 to try again."; break;
            case DOCK_REVIEW_FAILED: message = "Transcription unavailable. Hold K3 to try again."; break;
            case DOCK_REVIEW_QUEUED: message = "Queued in Codex"; break;
            case DOCK_REVIEW_QUEUE_FAILED: message = "Codex queue result not confirmed"; break;
            default: break;
            }
            show_voice_message(remaining < 0 && message ? message : dock_voice_message());
        }
    }

    lv_obj_t *home_ = nullptr;
    lv_obj_t *sessions_ = nullptr;
    lv_obj_t *bluetooth_ = nullptr;
    lv_obj_t *detail_ = nullptr;
    lv_obj_t *current_ = nullptr;
    lv_obj_t *swipe_image_ = nullptr;
    lv_obj_t *swipe_shield_ = nullptr;
    lv_obj_t *swipe_target_ = nullptr;
    lv_draw_buf_t *swipe_snapshot_ = nullptr;
    bool swiping_ = false;
    lv_obj_t *home_status_ = nullptr;
    lv_obj_t *sessions_status_ = nullptr;
    lv_timer_t *bluetooth_timer_ = nullptr;
    lv_timer_t *keys_timer_ = nullptr;
    Key back_key_{GPIO_NUM_0};
    Key confirm_key_{GPIO_NUM_18};
    bluetooth_view_t bluetooth_view_{};
    threads_detail_view_t detail_view_{};
    dock_session_row_t detail_target_{};
    bool voice_engaged_ = false;
    const char *voice_message_ = nullptr;
    threads_view_t *threads_view_ = nullptr;
};

}  // namespace

int install_threads_app(esp_brookesia::systems::phone::Phone &desktop)
{
    static ThreadsApp app;
    return desktop.installApp(app);
}
