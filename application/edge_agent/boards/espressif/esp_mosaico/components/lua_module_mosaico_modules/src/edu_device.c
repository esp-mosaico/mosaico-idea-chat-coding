/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
// The BSP driver, not the caller, owns the slot lease. All handles belong to one VM.
#include <string.h>
#include "bsp/power.h"
#include "claw_lua_module.h"
#include "claw_lua_wait.h"
#include "esp_log.h"
#include "lauxlib.h"
#include "mosaico_edu.h"
#include "mosaico_module_key_array.h"
#include "mosaico_module_rotary_knob.h"
#include "mosaico_module_lighting_ctrl_1.h"
#include "mosaico_module_lighting_ctrl_2.h"
#include "mosaico_module_side_power.h"
#include "mosaico_module_touch_exp.h"
#include "mosaico_module_motion_ctrl.h"
#include "mosaico_module_drive_gen.h"
#include "mosaico_module_ir_env.h"
#include "mosaico_module_dual_nfc.h"

#define EDU_MT "mosaico_modules.education"
#define OPEN_TIMEOUT_MS 80
#define RGB_STRIP_COUNT 16
#define MONO_STRIP_COUNT 512
#define STRIP_BRIGHTNESS 8
#define NFC_PAGE 4

typedef struct {
    claw_lua_guard_t guard;
    mosaico_module_mgr_info_t info;
    mosaico_module_mgr_slot_t slot;
    uint32_t generation;
    mosaico_board_type_t type;
    bool active, light2, learning, emulating;
    uint8_t ring;
    union {
        mosaico_key_array_handle_t keys;
        mosaico_rotary_knob_handle_t knob;
        mosaico_lighting_ctrl_1_handle_t rgb;
        mosaico_lighting_ctrl_2_handle_t mono;
        mosaico_side_power_handle_t power;
        mosaico_ir_env_handle_t ir;
        mosaico_touch_exp_handle_t touch;
        mosaico_motion_ctrl_handle_t motion;
        mosaico_drive_gen_handle_t drive;
        mosaico_dual_nfc_handle_t nfc;
    };
    union {
        mosaico_ir_env_learned_code_t learned;
        mosaico_touch_exp_state_t touch_state;
        uint8_t matrix[MOSAICO_LIGHTING_CTRL_2_MATRIX_PIXELS];
    };
} device_t;

static int failure(lua_State *L, esp_err_t err)
{
    return claw_lua_module_error(L, "hardware_error", esp_err_to_name(err));
}

static esp_err_t open_driver(device_t *d)
{
    const bool left = d->slot == MOSAICO_MODULE_MGR_SLOT_LEFT;
    // H13 / H15 on the right are the console. Never take them from UART0.
#define CONFIGURE(name, upper) mosaico_##name##_config_t cfg = MOSAICO_##upper##_DEFAULT_CONFIG(); \
    cfg.slot = d->slot; cfg.discovery_timeout_ms = OPEN_TIMEOUT_MS
    switch (d->type) {
    case MOSAICO_BOARD_TYPE_KEY_ARRAY: {
        CONFIGURE(key_array, KEY_ARRAY);
        cfg.enable_leds = left;
        return mosaico_key_array_open(&cfg, &d->keys);
    }
    case MOSAICO_BOARD_TYPE_ROTARY_KNOB: {
        CONFIGURE(rotary_knob, ROTARY_KNOB);
        d->ring = cfg.ring_led_count;
        return mosaico_rotary_knob_open(&cfg, &d->knob);
    }
    case MOSAICO_BOARD_TYPE_LIGHTING_CTRL: {
        if (d->light2) {
            CONFIGURE(lighting_ctrl_2, LIGHTING_CTRL_2);
            cfg.ext_strip_leds = MONO_STRIP_COUNT;
            cfg.enable_vbat_adc = true;
            cfg.ext_strip_brightness = STRIP_BRIGHTNESS;
            return mosaico_lighting_ctrl_2_open(&cfg, &d->mono);
        }
        CONFIGURE(lighting_ctrl_1, LIGHTING_CTRL_1);
        cfg.ext_strip_leds = RGB_STRIP_COUNT;
        cfg.enable_vbat_adc = true;
        cfg.ext_strip_brightness = STRIP_BRIGHTNESS;
        return mosaico_lighting_ctrl_1_open(&cfg, &d->rgb);
    }
    case MOSAICO_BOARD_TYPE_SIDE_POWER: {
        CONFIGURE(side_power, SIDE_POWER);
        return mosaico_side_power_open(&cfg, &d->power);
    }
    case MOSAICO_BOARD_TYPE_TOUCH_EXP: {
        mosaico_touch_exp_config_t cfg = MOSAICO_TOUCH_EXP_DEFAULT_CONFIG();
        cfg.discovery_timeout_ms = OPEN_TIMEOUT_MS;
        return mosaico_touch_exp_open(&cfg, &d->touch);
    }
    case MOSAICO_BOARD_TYPE_MOTION_CTRL: {
        CONFIGURE(motion_ctrl, MOTION_CTRL);
        if (left) {
            cfg.servo_enable_mask = MOSAICO_MOTION_CTRL_SERVO_ALL;
        }
        return mosaico_motion_ctrl_open(&cfg, &d->motion);
    }
    case MOSAICO_BOARD_TYPE_IR_ENV: {
        CONFIGURE(ir_env, IR_ENV);
        return mosaico_ir_env_open(&cfg, &d->ir);
    }
    case MOSAICO_BOARD_TYPE_DRIVE_GEN: {
        CONFIGURE(drive_gen, DRIVE_GEN);
        return mosaico_drive_gen_open(&cfg, &d->drive);
    }
    case MOSAICO_BOARD_TYPE_DUAL_NFC: {
        CONFIGURE(dual_nfc, DUAL_NFC);
        return mosaico_dual_nfc_open(&cfg, &d->nfc);
    }
    default:
        return ESP_ERR_NOT_SUPPORTED;
    }
#undef CONFIGURE
}

static esp_err_t close_driver(device_t *d)
{
    switch (d->type) {
    case MOSAICO_BOARD_TYPE_KEY_ARRAY:
        return mosaico_key_array_close(d->keys);
    case MOSAICO_BOARD_TYPE_ROTARY_KNOB:
        return mosaico_rotary_knob_close(d->knob);
    case MOSAICO_BOARD_TYPE_LIGHTING_CTRL:
        return d->light2 ? mosaico_lighting_ctrl_2_close(d->mono) : mosaico_lighting_ctrl_1_close(d->rgb);
    case MOSAICO_BOARD_TYPE_SIDE_POWER:
        return mosaico_side_power_close(d->power);
    case MOSAICO_BOARD_TYPE_TOUCH_EXP:
        return mosaico_touch_exp_close(d->touch);
    case MOSAICO_BOARD_TYPE_MOTION_CTRL:
        return mosaico_motion_ctrl_close(d->motion);
    case MOSAICO_BOARD_TYPE_IR_ENV:
        return mosaico_ir_env_close(d->ir);
    case MOSAICO_BOARD_TYPE_DRIVE_GEN:
        return mosaico_drive_gen_close(d->drive);
    case MOSAICO_BOARD_TYPE_DUAL_NFC:
        return mosaico_dual_nfc_close(d->nfc);
    default:
        return ESP_ERR_INVALID_STATE;
    }
}

static void release_guard(claw_lua_guard_t *guard)
{
    device_t *d = (device_t *)guard;
    if (d->active && close_driver(d) != ESP_OK) {
        ESP_LOGE(EDU_MT, "Driver cleanup failed");
    }
    d->active = false;
}

static int close_device(lua_State *L)
{
    device_t *d = luaL_checkudata(L, 1, EDU_MT);
    if (d->active) {
        esp_err_t err = close_driver(d);
        if (err != ESP_OK) {
            return failure(L, err);
        }
        d->active = false;
        claw_lua_guard_detach(&d->guard);
    }
    lua_pushboolean(L, true);
    return 1;
}

static int collect_device(lua_State *L)
{
    device_t *d = luaL_checkudata(L, 1, EDU_MT);
    if (d->active) {
        claw_lua_guard_detach(&d->guard);
        release_guard(&d->guard);
    }
    return 0;
}

static bool connected(device_t *d)
{
    return d->active && mosaico_module_mgr_get_info(d->slot, &d->info) == ESP_OK &&
           d->info.generation == d->generation && d->info.owner_state == MOSAICO_MODULE_OWNER_CLAIMED &&
           mosaico_edu_app(&d->info) != NULL;
}

static int integer(lua_State *L, int index, int min, int max)
{
    lua_Integer v = luaL_checkinteger(L, index);
    luaL_argcheck(L, v >= min && v <= max, index, "out of range");
    return (int)v;
}

static void number(lua_State *L, const char *key, lua_Number n)
{
    lua_pushnumber(L, n);
    lua_setfield(L, -2, key);
}

static void text(lua_State *L, const char *key, const char *s)
{
    lua_pushstring(L, s);
    lua_setfield(L, -2, key);
}

static void hex(char *s, const uint8_t *bytes, size_t n)
{
    static const char digits[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; ++i) {
        *s++ = digits[bytes[i] >> 4];
        *s++ = digits[bytes[i] & 15];
    }
    *s = 0;
}

static esp_err_t nfc_read(lua_State *L, device_t *d, const char *action)
{
    if (d->emulating) {
        bool hit = false;
        esp_err_t err = mosaico_dual_nfc_emulate_step(d->nfc, 20, &hit);
        number(L, "hit", hit);
        return err;
    }
    mosaico_dual_nfc_tag_t tag = {0};
    esp_err_t err = mosaico_dual_nfc_poll_tag(d->nfc, &tag);
    if (err != ESP_OK) {
        if (!action && (err == ESP_ERR_TIMEOUT || err == ESP_ERR_NOT_FOUND)) {
            return ESP_OK;
        }
        return err;
    }
    char uid[2 * MOSAICO_DUAL_NFC_MAX_UID_LEN + 1];
    hex(uid, tag.uid, tag.uid_len);
    uint8_t pages[16];
    if (action && !strcmp(action, "write")) {
        // A confirmation applies to this specific card only, never a later tag.
        const char *expected = lua_tostring(L, 3);
        static const uint8_t data[] = {'E', 'D', 'U', '2'};
        err = expected && !strcmp(uid, expected) && tag.sak == 0 ?
              mosaico_dual_nfc_tag_write_page(d->nfc, NFC_PAGE, data) : ESP_ERR_INVALID_STATE;
    }
    if (err == ESP_OK && action) {
        err = mosaico_dual_nfc_tag_read_pages(d->nfc, NFC_PAGE, pages);
    }
    (void)mosaico_dual_nfc_tag_halt(d->nfc);
    text(L, "uid", uid);
    if (action && err == ESP_OK) {
        char data[sizeof(pages) * 2 + 1];
        hex(data, pages, sizeof(pages));
        text(L, "data", data);
    }
    return err;
}

static esp_err_t ir_read(lua_State *L, device_t *d, bool sensors)
{
    if (sensors) {
        mosaico_ir_env_data_t data;
        esp_err_t err = mosaico_ir_env_read_sensors(d->ir, &data);
        if (err != ESP_OK) {
            return err;
        }
        number(L, "temperature", data.temperature_c);
        number(L, "humidity", data.humidity_rh);
        number(L, "light", data.light_percent);
        number(L, "lux", data.light_lux_approx);
    }
    if (d->learning) {
        esp_err_t err = mosaico_ir_env_learn_poll(d->ir, &d->learned);
        if (err == ESP_OK) {
            d->learning = false;
            number(L, "pulses", d->learned.pulse_count);
        } else if (err != ESP_ERR_TIMEOUT) {
            return err;
        }
    } else {
        mosaico_ir_env_nec_frame_t frame;
        esp_err_t err = mosaico_ir_env_receive_nec(d->ir, &frame, 0);
        if (err == ESP_OK) {
            number(L, "address", frame.address);
            number(L, "command", frame.command);
        } else if (err != ESP_ERR_TIMEOUT) {
            return err;
        }
    }
    return ESP_OK;
}

static int read_device(lua_State *L)
{
    device_t *d = luaL_checkudata(L, 1, EDU_MT);
    const char *action = luaL_optstring(L, 2, NULL);
    if (!connected(d)) {
        return claw_lua_module_error(L, "detached", "slot changed");
    }
    lua_createtable(L, 0, 8);
    esp_err_t err = ESP_OK;
    switch (d->type) {
    case MOSAICO_BOARD_TYPE_KEY_ARRAY: {
        mosaico_key_array_state_t s = {0};
        err = mosaico_key_array_scan(d->keys, &s);
        number(L, "mask", s.pressed_mask);
        number(L, "down", s.just_pressed_mask);
        break;
    }
    case MOSAICO_BOARD_TYPE_ROTARY_KNOB: {
        mosaico_rotary_knob_state_t s = {0};
        err = mosaico_rotary_knob_read(d->knob, &s);
        number(L, "position", s.position);
        number(L, "pressed", s.pressed);
        break;
    }
    case MOSAICO_BOARD_TYPE_LIGHTING_CTRL: {
        int mv = 0;
        err = d->light2 ? mosaico_lighting_ctrl_2_read_vbat_mv(d->mono, &mv) :
              mosaico_lighting_ctrl_1_read_vbat_mv(d->rgb, &mv);
        number(L, "mv", mv);
        break;
    }
    case MOSAICO_BOARD_TYPE_SIDE_POWER: {
        mosaico_side_power_data_t s = {0};
        err = mosaico_side_power_read(d->power, &s);
        number(L, "mv", s.battery_mv);
        number(L, "level", s.level_percent);
        number(L, "slope", s.slope_mv_per_min);
        text(L, "chemistry", mosaico_side_power_detected_chem_to_str(s.detected_chemistry));
        text(L, "state", mosaico_side_power_charge_state_to_str(s.charge_state));
        break;
    }
    case MOSAICO_BOARD_TYPE_TOUCH_EXP: {
        mosaico_touch_exp_state_t *s = &d->touch_state;
        err = mosaico_touch_exp_read(d->touch, s);
        number(L, "mask", s->touch_mask);
        number(L, "active", s->pad_active);
        number(L, "x", s->pad_col_position_permille);
        number(L, "y", s->pad_row_position_permille);
        number(L, "body", s->body_state);
        number(L, "span", s->body_span);
        number(L, "d1", s->d1_mv);
        number(L, "d2", s->d2_mv);
        break;
    }
    case MOSAICO_BOARD_TYPE_DRIVE_GEN: {
        mosaico_drive_gen_telemetry_t s = {0};
        err = mosaico_drive_gen_read(d->drive, &s);
        number(L, "mv", s.vbuf_mv);
        number(L, "energy", s.stored_energy_mj);
        number(L, "charge", s.cap_charge_percent);
        number(L, "count", s.encoder_count);
        number(L, "rpm", s.shaft_rpm);
        number(L, "drive", s.mode == MOSAICO_DRIVE_GEN_MODE_DRIVE);
        number(L, "speed", s.drive_permille);
        break;
    }
    case MOSAICO_BOARD_TYPE_IR_ENV:
        err = ir_read(L, d, action && !strcmp(action, "sensors"));
        break;
    case MOSAICO_BOARD_TYPE_DUAL_NFC:
        if (action && strcmp(action, "read") && strcmp(action, "write")) {
            return luaL_argerror(L, 2, "expected read or write");
        }
        err = nfc_read(L, d, action);
        break;
    default:
        break;
    }
    return err == ESP_OK ? 1 : failure(L, err);
}

static esp_err_t pixels(lua_State *L, device_t *d)
{
    luaL_checktype(L, 3, LUA_TTABLE);
    size_t n = 0;
    switch (d->type) {
    case MOSAICO_BOARD_TYPE_LIGHTING_CTRL:
        n = d->light2 ? MOSAICO_LIGHTING_CTRL_2_MATRIX_PIXELS : MOSAICO_LIGHTING_CTRL_1_MATRIX_PIXELS;
        break;
    case MOSAICO_BOARD_TYPE_KEY_ARRAY:
        n = MOSAICO_KEY_ARRAY_LED_COUNT;
        break;
    case MOSAICO_BOARD_TYPE_ROTARY_KNOB:
        n = d->ring;
        break;
    case MOSAICO_BOARD_TYPE_TOUCH_EXP:
        n = MOSAICO_TOUCH_EXP_LED_COUNT;
        break;
    default:
        return ESP_ERR_NOT_SUPPORTED;
    }
    luaL_argcheck(L, lua_rawlen(L, 3) == n, 3, "incorrect frame length");
    union {
        mosaico_key_array_rgb_t keys[MOSAICO_KEY_ARRAY_LED_COUNT];
        mosaico_rotary_knob_rgb_t knob[MOSAICO_ROTARY_KNOB_MAX_LED_COUNT];
        mosaico_touch_exp_rgb_t touch[MOSAICO_TOUCH_EXP_LED_COUNT];
        mosaico_lighting_rgb_t rgb[MOSAICO_LIGHTING_CTRL_1_MATRIX_PIXELS];
    } frame;
    for (size_t i = 0; i < n; ++i) {
        lua_rawgeti(L, 3, i + 1);
        lua_Integer v = luaL_checkinteger(L, -1);
        luaL_argcheck(L, v >= 0 && v <= (d->light2 ? 255 : 0xffffff), 3, "invalid pixel");
        lua_pop(L, 1);
        uint8_t r = v >> 16, g = v >> 8, b = v;
        if (d->light2) {
            d->matrix[i] = b;
        } else if (d->type == MOSAICO_BOARD_TYPE_KEY_ARRAY) {
            frame.keys[i] = (mosaico_key_array_rgb_t) {
                r, g, b
            };
        } else if (d->type == MOSAICO_BOARD_TYPE_ROTARY_KNOB) {
            frame.knob[i] = (mosaico_rotary_knob_rgb_t) {
                r, g, b
            };
        } else if (d->type == MOSAICO_BOARD_TYPE_TOUCH_EXP) {
            frame.touch[i] = (mosaico_touch_exp_rgb_t) {
                r, g, b
            };
        } else {
            frame.rgb[i] = (mosaico_lighting_rgb_t) {
                r, g, b
            };
        }
    }
    switch (d->type) {
    case MOSAICO_BOARD_TYPE_KEY_ARRAY:
        return mosaico_key_array_led_write(d->keys, frame.keys, n);
    case MOSAICO_BOARD_TYPE_ROTARY_KNOB:
        return mosaico_rotary_knob_led_write(d->knob, frame.knob, n);
    case MOSAICO_BOARD_TYPE_TOUCH_EXP:
        return mosaico_touch_exp_led_write(d->touch, frame.touch, n);
    default:
        return d->light2 ? mosaico_lighting_ctrl_2_matrix_write(d->mono, d->matrix, n) :
               mosaico_lighting_ctrl_1_matrix_write(d->rgb, frame.rgb, n);
    }
}

static esp_err_t light_command(lua_State *L, device_t *d, const char *op)
{
    if (!strcmp(op, "pwm")) {
        int channel = integer(L, 3, 0, 2);
        int duty = integer(L, 4, 0, 255);
        return d->light2 ? mosaico_lighting_ctrl_2_pwm_set_channel(d->mono, channel, duty) :
               mosaico_lighting_ctrl_1_pwm_set_channel(d->rgb, channel, duty);
    }
    if (!strcmp(op, "strip")) {
        int c = integer(L, 3, 0, 0xffffff);
        uint8_t r = c >> 16, g = c >> 8, b = c;
        return d->light2 ? mosaico_lighting_ctrl_2_ext_strip_fill(d->mono, (mosaico_lighting_ctrl_2_rgb_t) {
            r, g, b
        }) :
            mosaico_lighting_ctrl_1_ext_strip_fill(d->rgb, (mosaico_lighting_rgb_t) {
            r, g, b
        });
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t ir_command(lua_State *L, device_t *d, const char *op)
{
    if (!strcmp(op, "learn") || !strcmp(op, "cancel")) {
        bool start = !strcmp(op, "learn");
        esp_err_t err = start ? mosaico_ir_env_learn_start(d->ir) : mosaico_ir_env_learn_cancel(d->ir);
        if (err == ESP_OK) {
            d->learning = start;
        }
        return err;
    }
    if (d->learning) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!strcmp(op, "send")) {
        int addr = integer(L, 3, 0, 255);
        return mosaico_ir_env_send_nec(d->ir, addr, integer(L, 4, 0, 255));
    }
    if (!strcmp(op, "replay") && d->learned.valid) {
        return mosaico_ir_env_send_learned(d->ir, &d->learned);
    }
    if (!strcmp(op, "loopback")) {
        mosaico_ir_env_loopback_result_t result = {0};
        esp_err_t err = mosaico_ir_env_loopback_test(d->ir, 0x10, 0x20, false, 300, &result);
        return err == ESP_OK && !result.rx_matched ? ESP_ERR_INVALID_RESPONSE : err;
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t nfc_mode(device_t *d, const char *op)
{
    if (strcmp(op, "reader") && strcmp(op, "emulate")) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    esp_err_t err = mosaico_dual_nfc_stop_rf(d->nfc);
    if (err == ESP_OK && !strcmp(op, "reader")) {
        err = mosaico_dual_nfc_start_reader(d->nfc);
        d->emulating = false;
    } else if (err == ESP_OK) {
        const mosaico_dual_nfc_card_config_t card = {.uid_tail = {0x45, 0x44, 0x55}, .atqa = 4};
        err = mosaico_dual_nfc_emulate_set_ndef_uri(d->nfc, 4, "espressif.com/esp-mosaico");
        if (err == ESP_OK) {
            err = mosaico_dual_nfc_start_card_emulation(d->nfc, &card);
        }
        d->emulating = err == ESP_OK;
    }
    return err;
}

static esp_err_t command(lua_State *L, device_t *d, const char *op)
{
    if (!strcmp(op, "pixels")) {
        return pixels(L, d);
    }
    switch (d->type) {
    case MOSAICO_BOARD_TYPE_KEY_ARRAY:
        if (!strcmp(op, "layout")) {
            int width = integer(L, 3, 3, 4);
            return mosaico_key_array_set_variant(d->keys, width == 3 ? MOSAICO_KEY_ARRAY_VARIANT_3X3 :
                                                 MOSAICO_KEY_ARRAY_VARIANT_4X4_RGB);
        }
        break;
    case MOSAICO_BOARD_TYPE_ROTARY_KNOB:
        if (!strcmp(op, "zero")) {
            return mosaico_rotary_knob_reset_position(d->knob, 0);
        }
        if (!strcmp(op, "ring")) {
            int count = integer(L, 3, 6, 8);
            luaL_argcheck(L, count != 7, 3, "expected 6 or 8 LEDs");
            esp_err_t err = mosaico_rotary_knob_set_led_count(d->knob, count);
            if (err == ESP_OK) {
                d->ring = count;
            }
            return err;
        }
        break;
    case MOSAICO_BOARD_TYPE_LIGHTING_CTRL:
        return light_command(L, d, op);
    case MOSAICO_BOARD_TYPE_SIDE_POWER:
        if (!strcmp(op, "chemistry")) {
            return mosaico_side_power_set_chemistry(d->power, integer(L, 3, 0, 2));
        }
        break;
    case MOSAICO_BOARD_TYPE_TOUCH_EXP:
        if (!strcmp(op, "body_sampling")) {
            /* Upstream mosaico_module_touch_exp samples the body bridge unconditionally. */
            (void)integer(L, 3, 0, 1);
            return ESP_OK;
        }
        if (!strcmp(op, "calibrate")) {
            return mosaico_touch_exp_recalibrate_screws(d->touch);
        }
        break;
    case MOSAICO_BOARD_TYPE_MOTION_CTRL:
        if (!strcmp(op, "stop")) {
            return mosaico_motion_ctrl_motor_stop_all(d->motion);
        }
        if (!strcmp(op, "servo")) {
            int channel = integer(L, 3, 0, d->slot == MOSAICO_MODULE_MGR_SLOT_LEFT ? 3 : 1);
            int angle = integer(L, 4, -1, 180);
            return angle < 0 ? mosaico_motion_ctrl_servo_set_pulse_us(d->motion, channel, 0) :
                   mosaico_motion_ctrl_servo_set_angle(d->motion, channel, angle);
        }
        if (!strcmp(op, "motor")) {
            int channel = integer(L, 3, 0, 1);
            return mosaico_motion_ctrl_motor_set_speed(d->motion, channel, integer(L, 4, -1000, 1000));
        }
        if (!strcmp(op, "brake")) {
            return mosaico_motion_ctrl_motor_brake(d->motion, integer(L, 3, 0, 1), true);
        }
        break;
    case MOSAICO_BOARD_TYPE_DRIVE_GEN:
        if (!strcmp(op, "mode")) {
            return mosaico_drive_gen_set_mode(d->drive, integer(L, 3, 0, 1));
        }
        if (!strcmp(op, "drive")) {
            return mosaico_drive_gen_set_drive(d->drive, integer(L, 3, -1000, 1000));
        }
        if (!strcmp(op, "brake")) {
            return mosaico_drive_gen_brake(d->drive, true);
        }
        if (!strcmp(op, "zero")) {
            return mosaico_drive_gen_reset_encoder(d->drive);
        }
        break;
    case MOSAICO_BOARD_TYPE_IR_ENV:
        return ir_command(L, d, op);
    case MOSAICO_BOARD_TYPE_DUAL_NFC:
        return nfc_mode(d, op);
    default:
        break;
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static int write_device(lua_State *L)
{
    device_t *d = luaL_checkudata(L, 1, EDU_MT);
    const char *op = luaL_checkstring(L, 2);
    if (!connected(d)) {
        return claw_lua_module_error(L, "detached", "slot changed");
    }
    esp_err_t err = command(L, d, op);
    if (err != ESP_OK) {
        return failure(L, err);
    }
    lua_pushboolean(L, true);
    return 1;
}

static int is_connected(lua_State *L)
{
    lua_pushboolean(L, connected(luaL_checkudata(L, 1, EDU_MT)));
    return 1;
}

static void register_device(lua_State *L)
{
    static const luaL_Reg methods[] = {
        {"connected", is_connected}, {"read", read_device}, {"write", write_device}, {"close", close_device}, {NULL, NULL}
    };
    if (luaL_newmetatable(L, EDU_MT)) {
        lua_pushcfunction(L, close_device);
        lua_setfield(L, -2, "__close");
        lua_pushcfunction(L, collect_device);
        lua_setfield(L, -2, "__gc");
        lua_pushboolean(L, false);
        lua_setfield(L, -2, "__metatable");
        lua_newtable(L);
        luaL_setfuncs(L, methods, 0);
        lua_setfield(L, -2, "__index");
    }
    lua_pop(L, 1);
}

int mosaico_edu_open(lua_State *L)
{
    static const char *const slots[] = {"left", "right", NULL};
    int slot = luaL_checkoption(L, 1, NULL, slots);
    const char *id = luaL_checkstring(L, 2);
    lua_Integer gen = luaL_checkinteger(L, 3);
    register_device(L);
    device_t *d = lua_newuserdatauv(L, sizeof(*d), 0);
    memset(d, 0, sizeof(*d));
    d->slot = slot == 0 ? MOSAICO_MODULE_MGR_SLOT_LEFT : MOSAICO_MODULE_MGR_SLOT_RIGHT;
    luaL_setmetatable(L, EDU_MT);
    esp_err_t err = mosaico_module_mgr_get_info(d->slot, &d->info);
    const char *matched = err == ESP_OK ? mosaico_edu_app(&d->info) : NULL;
    if (!matched || strcmp(id, matched) || d->info.generation != gen ||
            d->info.owner_state != MOSAICO_MODULE_OWNER_FREE) {
        return claw_lua_module_error(L, "unavailable", "slot changed or busy");
    }
    d->type = d->info.eeprom.board_type;
    d->light2 = d->type == MOSAICO_BOARD_TYPE_LIGHTING_CTRL &&
                d->info.eeprom.board_id == MOSAICO_LIGHTING_CTRL_2_BOARD_ID;
    err = bsp_power_set_codec_3v3(true);
    if (err == ESP_OK) {
        err = open_driver(d);
    }
    if (err != ESP_OK) {
        return failure(L, err);
    }
    d->active = true;
    claw_lua_guard_attach(L, &d->guard, EDU_MT, release_guard);
    // A successful claim advances generation. Retain the post-claim snapshot.
    err = mosaico_module_mgr_get_info(d->slot, &d->info);
    d->generation = d->info.generation;
    if (err != ESP_OK || d->generation != (uint32_t)gen + 1U ||
            !connected(d) || strcmp(id, mosaico_edu_app(&d->info))) {
        err = ESP_ERR_INVALID_STATE;
    } else if (d->type == MOSAICO_BOARD_TYPE_DUAL_NFC) {
        err = mosaico_dual_nfc_start_reader(d->nfc);
    }
    if (err != ESP_OK) {
        if (close_driver(d) == ESP_OK) {
            d->active = false;
            claw_lua_guard_detach(&d->guard);
        }
        return failure(L, err);
    }
    return 1;
}
