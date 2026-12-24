/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "mosaico_edu.h"
#include "mosaico_module_lighting_ctrl_1.h"
#include "mosaico_module_lighting_ctrl_2.h"

typedef struct {
    mosaico_board_type_t type;
    uint16_t variant; // Zero matches every board ID.
    const char *id;
} edu_entry_t;

static const edu_entry_t catalog[] = {
    {MOSAICO_BOARD_TYPE_KEY_ARRAY, 0, "edu_keypad"},
    {MOSAICO_BOARD_TYPE_ROTARY_KNOB, 0, "edu_knob"},
    {MOSAICO_BOARD_TYPE_LIGHTING_CTRL, MOSAICO_LIGHTING_CTRL_1_BOARD_ID, "edu_light_1"},
    {MOSAICO_BOARD_TYPE_LIGHTING_CTRL, MOSAICO_LIGHTING_CTRL_2_BOARD_ID, "edu_light_2"},
    {MOSAICO_BOARD_TYPE_SIDE_POWER, 0, "edu_power"},
    {MOSAICO_BOARD_TYPE_IR_ENV, 0, "edu_ir_env"},
    {MOSAICO_BOARD_TYPE_TOUCH_EXP, 0, "edu_touch"},
    {MOSAICO_BOARD_TYPE_MOTION_CTRL, 0, "edu_motion"},
    {MOSAICO_BOARD_TYPE_DRIVE_GEN, 0, "edu_drive"},
    {MOSAICO_BOARD_TYPE_DUAL_NFC, 0, "edu_nfc"},
};

const char *mosaico_edu_app(const mosaico_module_mgr_info_t *slot)
{
    if (!slot || slot->presence != MOSAICO_MODULE_PRESENCE_PRESENT ||
            slot->descriptor_state != MOSAICO_MODULE_DESCRIPTOR_VALID ||
            (slot->slot != MOSAICO_MODULE_MGR_SLOT_LEFT && slot->slot != MOSAICO_MODULE_MGR_SLOT_RIGHT)) {
        return NULL;
    }
    const mosaico_module_mgr_eeprom_v1_t *board = &slot->eeprom;
    if (board->board_type == MOSAICO_BOARD_TYPE_TOUCH_EXP && slot->slot != MOSAICO_MODULE_MGR_SLOT_LEFT) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(catalog) / sizeof(catalog[0]); ++i) {
        if (catalog[i].type == board->board_type && (!catalog[i].variant || catalog[i].variant == board->board_id)) {
            return catalog[i].id;
        }
    }
    return NULL;
}
