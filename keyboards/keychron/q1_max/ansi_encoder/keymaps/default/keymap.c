/* Copyright 2023 ~ 2025 @ Keychron (https://www.keychron.com)
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include QMK_KEYBOARD_H
#include "keychron_common.h"

#ifdef LK_WIRELESS_ENABLE
#    if defined(PROTOCOL_CHIBIOS)
#        include <usb_main.h>
extern host_driver_t chibios_driver;
#    endif
#    include "transport.h"
#    include "keychron_wireless_common.h"
#    include "indicator.h"
#    include "battery.h"
#    ifdef BAT_LEVEL_LED_LIST
#        include "bat_level_animation.h"
#    endif
#    ifdef FACTORY_TEST_ENABLE
#        include "factory_test.h"
#    endif
#endif

#define CTL_ESC     CTL_T(KC_ESC)               // Tap for Esc, hold for Ctrl

/* Transport-based RGB colors (hue, saturation — brightness is preserved) */
#define TP_24G_HUE  152   /* Blue */
#define TP_24G_SAT  255
#define TP_BT_HUE   190   /* Purple-ish for BT, just in case */
#define TP_BT_SAT   255

enum layers {
    MAC_BASE,
    MAC_FN,
    WIN_BASE,
    WIN_FN,
};

/* Custom keycodes for dedicated transport switching: USB and 2.4G */
enum custom_keycodes_user {
    KC_TP_USB = NEW_SAFE_RANGE,
    KC_TP_24G,
};

#ifdef LK_WIRELESS_ENABLE
/* KVM switch control.
 * A hybrid software/hardware KVM moves the mouse between hosts:
 *   Shift+F13 = attach mouse to the 2.4G host, Shift+F14 = release it back.
 * The KVM listens on the USB host, which stays cabled and enumerated at all
 * times (KEEP_USB_CONNECTION_IN_WIRELESS_MODE), so both taps have to be
 * delivered over USB. Reports follow host_get_driver(), which set_transport()
 * points at chibios_driver only while transport == TRANSPORT_USB - so each tap
 * is sequenced to land on the USB side of the switch:
 *   -> switching TO   2.4G: tap Shift+F13 first, still on USB, then switch
 *   -> switching FROM 2.4G: switch to USB first, then tap Shift+F14 */
#    define KVM_ATTACH_KC S(KC_F13)
#    define KVM_RELEASE_KC S(KC_F14)
/* Let the attach report reach the USB host before set_transport() hands the
 * driver over to wireless (it also sends an empty report and clear_keyboard()). */
#    define KVM_ATTACH_FLUSH_MS 50
/* Settle time after switching back to USB, before the release tap. */
#    define KVM_RELEASE_SETTLE_MS 50

typedef enum {
    KVM_IDLE,
    KVM_ATTACHED,    /* Shift+F13 tapped on USB, waiting for flush, then switch to 2.4G */
    KVM_RELEASING,   /* switched back to USB, waiting out settle, then tap Shift+F14 */
} kvm_state_t;

static kvm_state_t kvm_state = KVM_IDLE;
static uint32_t    kvm_timer = 0;

static void kvm_task(void) {
    switch (kvm_state) {
        case KVM_IDLE:
            break;

        case KVM_ATTACHED:
            if (timer_elapsed32(kvm_timer) >= KVM_ATTACH_FLUSH_MS) {
                set_transport_soft_override(TRANSPORT_P2P4);
                kvm_state = KVM_IDLE;
            }
            break;

        case KVM_RELEASING:
            if (timer_elapsed32(kvm_timer) >= KVM_RELEASE_SETTLE_MS) {
                if (get_transport() == TRANSPORT_USB) {
                    tap_code16(KVM_RELEASE_KC);
                }
                kvm_state = KVM_IDLE;
            }
            break;
    }
}

#    ifdef RGB_MATRIX_ENABLE
/* Render the wireless transport's solid colour as a post-effect overlay instead
 * of mutating rgb_matrix_config. Leaving rgb_matrix_config untouched means:
 *   - indicator.c's indicator_eeconfig_reload() can never race or latch stale
 *     hue/sat/mode/val values across rapid transport switches;
 *   - brightness/toggle adjustments while on 2.4G never overwrite EEPROM with
 *     the 2.4G blue / SOLID_COLOR state;
 *   - switching back to USB restores the user's profile on the very next frame
 *     with no EEPROM reload needed. */
bool rgb_matrix_indicators_advanced_user(uint8_t led_min, uint8_t led_max) {
    transport_t tp = get_transport();
    if (tp == TRANSPORT_USB) return true;

    /* Yield to Keychron's wireless/battery/factory overlays when active. */
    if (indicator_is_running() || battery_is_critical_low() || battery_is_empty()) {
        return true;
    }
#        ifdef BAT_LEVEL_LED_LIST
    if (bat_level_animiation_actived()) {
        return true;
    }
#        endif
#        ifdef FACTORY_TEST_ENABLE
    if (factory_reset_indicating()) {
        return true;
    }
#        endif

    uint8_t hue, sat;
    if (tp == TRANSPORT_P2P4) {
        hue = TP_24G_HUE;
        sat = TP_24G_SAT;
    } else if (tp == TRANSPORT_BLUETOOTH) {
        hue = TP_BT_HUE;
        sat = TP_BT_SAT;
    } else {
        return true;
    }

    rgb_t rgb     = hsv_to_rgb((hsv_t){hue, sat, rgb_matrix_get_val()});
    bool  caps_on = host_keyboard_led_state().caps_lock;
    for (uint8_t i = led_min; i < led_max; i++) {
#        ifdef CAPS_LOCK_INDEX
        if (caps_on && i == CAPS_LOCK_INDEX) continue;
#        endif
        rgb_matrix_set_color(i, rgb.r, rgb.g, rgb.b);
    }

    return true;
}
#    endif

#    if defined(PROTOCOL_CHIBIOS)
/* Sideband USB keyboard report for keys (F13-F24) that must reach the USB host
 * even while 2.4G/BT is active. Keeps its own report state so held keys and
 * modifiers never leak between the wireless and USB hosts. */
static report_keyboard_t usb_sideband_report = {0};

static void usb_sideband_flush(void) {
    if (USB_DRIVER.state != USB_ACTIVE) return;
#        ifdef KEYBOARD_SHARED_EP
    usb_sideband_report.report_id = REPORT_ID_KEYBOARD;
#        endif
    chibios_driver.send_keyboard(&usb_sideband_report);
}

static void usb_sideband_press(uint8_t kc) {
    uint8_t mods = get_mods() | get_weak_mods();
#        ifndef NO_ACTION_ONESHOT
    mods |= get_oneshot_mods();
#        endif
    usb_sideband_report.mods = mods;

    bool placed = false;
    for (uint8_t i = 0; i < KEYBOARD_REPORT_KEYS; i++) {
        if (usb_sideband_report.keys[i] == kc) {
            placed = true;
            break;
        }
    }
    if (!placed) {
        for (uint8_t i = 0; i < KEYBOARD_REPORT_KEYS; i++) {
            if (usb_sideband_report.keys[i] == 0) {
                usb_sideband_report.keys[i] = kc;
                break;
            }
        }
    }
    usb_sideband_flush();
}

static bool usb_sideband_release(uint8_t kc) {
    bool found   = false;
    bool any_set = false;
    for (uint8_t i = 0; i < KEYBOARD_REPORT_KEYS; i++) {
        if (usb_sideband_report.keys[i] == kc) {
            usb_sideband_report.keys[i] = 0;
            found                       = true;
        } else if (usb_sideband_report.keys[i] != 0) {
            any_set = true;
        }
    }
    if (!found) return false;

    if (!any_set) {
        usb_sideband_report.mods = 0;
    }
    usb_sideband_flush();
    return true;
}
#    endif

void matrix_scan_user(void) {
    kvm_task();
}
#endif

// clang-format off
const uint16_t PROGMEM keymaps[][MATRIX_ROWS][MATRIX_COLS] = {
 [MAC_BASE] = LAYOUT_ansi_82(
        KC_ESC,   KC_F1,    KC_F2,    KC_F3,    KC_F4,    KC_F5,    KC_F6,    KC_F7,    KC_F8,    KC_F9,    KC_F10,   KC_F11,   KC_F12,   KC_DEL,             KC_MUTE,
        KC_GRV,   KC_1,     KC_2,     KC_3,     KC_4,     KC_5,     KC_6,     KC_7,     KC_8,     KC_9,     KC_0,     KC_MINS,  KC_EQL,   KC_BSPC,            KC_PGUP,
        KC_TAB,   KC_Q,     KC_W,     KC_E,     KC_R,     KC_T,     KC_Y,     KC_U,     KC_I,     KC_O,     KC_P,     KC_LBRC,  KC_RBRC,  KC_BSLS,            KC_PGDN,
        CTL_ESC,  KC_A,     KC_S,     KC_D,     KC_F,     KC_G,     KC_H,     KC_J,     KC_K,     KC_L,     KC_SCLN,  KC_QUOT,            KC_ENT,             KC_HOME,
        KC_LSFT,            KC_Z,     KC_X,     KC_C,     KC_V,     KC_B,     KC_N,     KC_M,     KC_COMM,  KC_DOT,   KC_SLSH,            KC_RSFT,  KC_UP,
        KC_HYPR,  KC_LGUI,  KC_LALT,                                KC_SPC,                                 KC_RALT,  MO(MAC_FN),KC_DEL,   KC_LEFT,  KC_DOWN,  KC_RGHT),

    [MAC_FN] = LAYOUT_ansi_82(
        _______,  KC_F13,   KC_F14,   KC_F15,   KC_F16,   KC_F17,   KC_F18,   KC_F19,   KC_F20,   KC_F21,   KC_F22,   KC_F23,   KC_F24,   _______,            RGB_TOG,
        _______,  KC_F1,    KC_F2,    KC_F3,    KC_F4,    KC_F5,    KC_F6,    KC_F7,    KC_F8,    KC_F9,    KC_F10,   KC_F11,   KC_F12,   KC_DEL,             KC_TP_24G,
        RGB_TOG,  RGB_MOD,  RGB_VAI,  RGB_HUI,  RGB_SAI,  RGB_SPI,  _______,  KC_PGUP,  KC_HOME,  KC_PGDN,  KC_PSCR,  _______,  _______,  _______,            _______,
        _______,  RGB_RMOD, RGB_VAD,  RGB_HUD,  RGB_SAD,  RGB_SPD,  KC_LEFT,  KC_DOWN,  KC_UP,    KC_RIGHT, KC_INS,   KC_DELETE,          _______,            KC_TP_USB,
        _______,            _______,  _______,  _______,  _______,  BAT_LVL,  NK_TOGG,  _______,  KC_END,   _______,  _______,            _______,  _______,
        _______,  _______,  _______,                                _______,                                _______,  _______,  _______,  _______,  _______,  _______),

    [WIN_BASE] = LAYOUT_ansi_82(
        KC_ESC,   KC_F1,    KC_F2,    KC_F3,    KC_F4,    KC_F5,    KC_F6,    KC_F7,    KC_F8,    KC_F9,    KC_F10,   KC_F11,   KC_F12,   KC_DEL,             KC_MUTE,
        KC_GRV,   KC_1,     KC_2,     KC_3,     KC_4,     KC_5,     KC_6,     KC_7,     KC_8,     KC_9,     KC_0,     KC_MINS,  KC_EQL,   KC_BSPC,            KC_PGUP,
        KC_TAB,   KC_Q,     KC_W,     KC_E,     KC_R,     KC_T,     KC_Y,     KC_U,     KC_I,     KC_O,     KC_P,     KC_LBRC,  KC_RBRC,  KC_BSLS,            KC_PGDN,
        CTL_ESC,  KC_A,     KC_S,     KC_D,     KC_F,     KC_G,     KC_H,     KC_J,     KC_K,     KC_L,     KC_SCLN,  KC_QUOT,            KC_ENT,             KC_HOME,
        KC_LSFT,            KC_Z,     KC_X,     KC_C,     KC_V,     KC_B,     KC_N,     KC_M,     KC_COMM,  KC_DOT,   KC_SLSH,            KC_RSFT,  KC_UP,
        KC_HYPR,  KC_LGUI,  KC_LALT,                        LT(WIN_FN,KC_SPC),                              KC_RALT,  KC_INS,   KC_DEL,   KC_LEFT,  KC_DOWN,  KC_RGHT),

    [WIN_FN] = LAYOUT_ansi_82(
        _______,  KC_F13,   KC_F14,   KC_F15,   KC_F16,   KC_F17,   KC_F18,   KC_F19,   KC_F20,   KC_F21,   KC_F22,   KC_F23,   KC_F24,   _______,            RGB_TOG,
        _______,  KC_F1,    KC_F2,    KC_F3,    KC_F4,    KC_F5,    KC_F6,    KC_F7,    KC_F8,    KC_F9,    KC_F10,   KC_F11,   KC_F12,   KC_DEL,             KC_TP_24G,
        RGB_TOG,  RGB_MOD,  RGB_VAI,  RGB_HUI,  RGB_SAI,  RGB_SPI,  _______,  KC_PGUP,  KC_HOME,  KC_PGDN,  KC_PSCR,  _______,  _______,  _______,            _______,
        _______,  RGB_RMOD, RGB_VAD,  RGB_HUD,  RGB_SAD,  RGB_SPD,  KC_LEFT,  KC_DOWN,  KC_UP,    KC_RIGHT, KC_INS,   KC_DELETE,          _______,            KC_TP_USB,
        _______,            _______,  _______,  _______,  _______,  BAT_LVL,  NK_TOGG,  _______,  KC_END,   _______,  _______,            _______,  _______,
        _______,  _______,  _______,                                _______,                                _______,  _______,  _______,  _______,  _______,  _______),
};

// clang-format on
#if defined(ENCODER_MAP_ENABLE)
const uint16_t PROGMEM encoder_map[][NUM_ENCODERS][2] = {
    [MAC_BASE] = {ENCODER_CCW_CW(KC_VOLD, KC_VOLU)},
    [MAC_FN]   = {ENCODER_CCW_CW(RGB_VAD, RGB_VAI)},
    [WIN_BASE] = {ENCODER_CCW_CW(KC_VOLD, KC_VOLU)},
    [WIN_FN]   = {ENCODER_CCW_CW(RGB_VAD, RGB_VAI)},
};
#endif // ENCODER_MAP_ENABLE

#ifdef RAW_ENABLE
/* Remote bootloader entry, so flash.rb can reflash without the unplug +
 * hold-Esc dance. 0xAC is free in keychron_common.c's command space, which
 * uses 0xA0-0xA3 for info, 0xA9 analog, 0xAA lkbt51 DFU, 0xAB factory test.
 * The magic word keeps a stray report from rebooting the keyboard.
 *
 * Raw HID arrives on the USB OUT endpoint regardless of the active transport
 * (host_set_driver() only steers outbound reports), so this works in 2.4G
 * mode too, as long as the cable is in. */
#    define KC_CMD_BOOTLOADER 0xAC
#    define KC_CMD_BOOT_MAGIC_0 'K'
#    define KC_CMD_BOOT_MAGIC_1 'B'

bool raw_hid_receive_keychron(uint8_t *data, uint8_t length) {
    if (length >= 3 && data[0] == KC_CMD_BOOTLOADER && data[1] == KC_CMD_BOOT_MAGIC_0 && data[2] == KC_CMD_BOOT_MAGIC_1) {
        bootloader_jump(); /* does not return */
        return false;
    }

    return true;
}
#endif

void keyboard_post_init_user(void) {
}

bool process_record_user(uint16_t keycode, keyrecord_t *record) {
    if (!process_record_keychron_common(keycode, record)) {
        return false;
    }

#ifdef LK_WIRELESS_ENABLE
    switch (keycode) {
        case KC_TP_USB:
            if (record->event.pressed) {
                /* Ignore presses while a KVM handover is still in flight */
                if (kvm_state != KVM_IDLE) return false;

                if (get_transport() == TRANSPORT_USB) {
                    /* Already on USB: lock soft override and re-tap release in
                     * case the KVM mouse drifted out of sync. */
                    set_transport_soft_override(TRANSPORT_USB);
                    tap_code16(KVM_RELEASE_KC);
                } else {
                    /* Leaving wireless: switch back to USB first, then release
                     * the mouse from there. The tap happens in kvm_task(). */
                    set_transport_soft_override(TRANSPORT_USB);
                    kvm_timer = timer_read32();
                    kvm_state = KVM_RELEASING;
                }
            }
            return false;

        case KC_TP_24G:
            if (record->event.pressed) {
                /* Ignore presses while a KVM handover is still in flight */
                if (kvm_state != KVM_IDLE) return false;

                if (get_transport() == TRANSPORT_P2P4) {
                    /* Already on 2.4G: do not send KVM_ATTACH_KC over wireless */
                    return false;
                }

                if (get_transport() == TRANSPORT_USB) {
                    /* Entering 2.4G from USB: attach the mouse while still on
                     * USB. The switch happens in kvm_task() after the flush. */
                    tap_code16(KVM_ATTACH_KC);
                    kvm_timer = timer_read32();
                    kvm_state = KVM_ATTACHED;
                } else {
                    /* Switching from BT directly to 2.4G: not on USB, so just
                     * switch transport without sending a USB KVM tap. */
                    set_transport_soft_override(TRANSPORT_P2P4);
                }
            }
            return false;
#    if defined(PROTOCOL_CHIBIOS)
        case KC_F13 ... KC_F24:
            if (record->event.pressed) {
                if (get_transport() != TRANSPORT_USB) {
                    usb_sideband_press((uint8_t)keycode);
                    return false;
                }
            } else if (usb_sideband_release((uint8_t)keycode)) {
                return false;
            }
            break;
#    endif
    }
#endif

    return true;
}
