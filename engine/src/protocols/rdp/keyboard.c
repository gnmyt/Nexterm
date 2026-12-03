/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */


#include "decompose.h"
#include "keyboard.h"
#include "keymap.h"
#include "log.h"

#include <freerdp/freerdp.h>
#include <freerdp/input.h>

#include <stdlib.h>

static int nx_rdp_keyboard_lock_flag(const int keysym) {

    switch (keysym) {

        case NX_RDP_KEYSYM_SCROLL_LOCK:
            return KBD_SYNC_SCROLL_LOCK;

        case NX_RDP_KEYSYM_KANA_LOCK:
            return KBD_SYNC_KANA_LOCK;

        case NX_RDP_KEYSYM_NUM_LOCK:
            return KBD_SYNC_NUM_LOCK;

        case NX_RDP_KEYSYM_CAPS_LOCK:
            return KBD_SYNC_CAPS_LOCK;

    }

    return 0;

}


static void nx_rdp_send_key_event(const nx_rdp_keyboard* keyboard,
        const int scancode, const int flags, const int pressed) {
    keyboard->sink->key(keyboard->sink_data, scancode, flags, pressed);
}

static void nx_rdp_send_unicode_event(const nx_rdp_keyboard* keyboard,
        const int codepoint) {
    keyboard->sink->unicode(keyboard->sink_data, codepoint);
}

static void nx_rdp_send_synchronize_event(const nx_rdp_keyboard* keyboard,
        const UINT32 flags) {
    keyboard->sink->synchronize(keyboard->sink_data, flags);
}

static nx_rdp_key** nx_rdp_keyboard_map_key(nx_rdp_keyboard* keyboard,
        const int keysym) {

    int index;

    if (keysym >= 0x0000 && keysym <= 0xFFFF)
        index = keysym;

    else if (keysym >= 0x1000000 && keysym <= 0x100FFFF)
        index = 0x10000 + (keysym & 0xFFFF);

    else
        return NULL;

    return &(keyboard->keys_by_keysym[index]);

}

static int nx_rdp_count_bits(unsigned int value) {

    int bits = 0;

    while (value) {
        bits += (int) (value & 1);
        value >>= 1;
    }

    return bits;

}

static int nx_rdp_keyboard_get_cost(nx_rdp_keyboard* keyboard,
        const nx_rdp_keysym_desc* def) {

    const unsigned int modifier_flags = nx_rdp_keyboard_get_modifier_flags(keyboard);

    int cost = 1;

    const unsigned int update_locks = (def->set_locks & ~keyboard->lock_flags) | (def->clear_locks & keyboard->lock_flags);
    cost += nx_rdp_count_bits(update_locks) * 2;

    const unsigned int update_modifiers = (def->clear_modifiers & modifier_flags) | (def->set_modifiers & ~modifier_flags);
    cost += nx_rdp_count_bits(update_modifiers);

    return cost;

}

static nx_rdp_key* nx_rdp_keyboard_get_key(nx_rdp_keyboard* keyboard,
        const int keysym) {

    nx_rdp_key** key_by_keysym = nx_rdp_keyboard_map_key(keyboard, keysym);
    if (key_by_keysym == NULL)
        return NULL;

    return *key_by_keysym;

}

static const nx_rdp_keysym_desc* nx_rdp_keyboard_get_definition(nx_rdp_keyboard* keyboard,
        const nx_rdp_key* key) {

    if (key->pressed != NULL)
        return key->pressed;

    const nx_rdp_keysym_desc* best_def = key->definitions[0];
    int best_cost = nx_rdp_keyboard_get_cost(keyboard, best_def);

    for (int i = 1; i < key->num_definitions; i++) {

        const nx_rdp_keysym_desc* def = key->definitions[i];
        const int cost = nx_rdp_keyboard_get_cost(keyboard, def);

        if (cost < best_cost) {
            best_def = def;
            best_cost = cost;
        }

    }

    return best_def;

}

static void nx_rdp_keyboard_add_mapping(nx_rdp_keyboard* keyboard,
        const nx_rdp_keysym_desc* mapping) {

    nx_rdp_key** key_by_keysym = nx_rdp_keyboard_map_key(keyboard, mapping->keysym);
    if (key_by_keysym == NULL) {
        LOG_DEBUG("[rdp] " "Ignoring unmappable keysym 0x%X", mapping->keysym);
        return;
    }

    if (*key_by_keysym == NULL) {

        if (keyboard->num_keys == NX_RDP_KEYBOARD_MAX_KEYSYMS) {
            LOG_DEBUG("[rdp] " "Key definition "
                    "for keysym 0x%X dropped: Keymap exceeds maximum "
                    "supported number of keysyms",
                    mapping->keysym);
            return;
        }

        *key_by_keysym = &keyboard->keys[keyboard->num_keys++];

    }

    nx_rdp_key* key = *key_by_keysym;

    if (key->num_definitions == NX_RDP_KEY_MAX_DEFINITIONS) {
        LOG_DEBUG("[rdp] " "Key definition "
                "for keysym 0x%X dropped: Maximum number of possible "
                "definitions has been reached for this keysym",
                mapping->keysym);
        return;
    }

    key->definitions[key->num_definitions++] = mapping;

}

static void nx_rdp_keyboard_load_keymap(nx_rdp_keyboard* keyboard,
        const nx_rdp_keymap* keymap) {

    if (keymap->parent != NULL)
        nx_rdp_keyboard_load_keymap(keyboard, keymap->parent);

    LOG_DEBUG("[rdp] " "Loading keymap \"%s\"", keymap->name);

    const nx_rdp_keysym_desc* mapping = keymap->mapping;
    while (mapping->keysym != 0) {
        nx_rdp_keyboard_add_mapping(keyboard, mapping++);
    }

}

nx_rdp_keyboard* nx_rdp_keyboard_alloc(const nx_rdp_keyboard_sink* sink,
        void* sink_data, const nx_rdp_keymap* keymap) {

    nx_rdp_keyboard* keyboard = calloc(1, sizeof(nx_rdp_keyboard));
    if (keyboard == NULL)
        return NULL;

    keyboard->sink = sink;
    keyboard->sink_data = sink_data;

    nx_rdp_keyboard_load_keymap(keyboard, keymap);

    return keyboard;

}

void nx_rdp_keyboard_free(nx_rdp_keyboard* keyboard) {
    free(keyboard);
}

int nx_rdp_keyboard_is_defined(nx_rdp_keyboard* keyboard, const int keysym) {

    return nx_rdp_keyboard_get_key(keyboard, keysym) != NULL;

}

int nx_rdp_keyboard_is_pressed(nx_rdp_keyboard* keyboard, const int keysym) {

    nx_rdp_key* key = nx_rdp_keyboard_get_key(keyboard, keysym);
    return key != NULL && key->pressed != NULL;

}

unsigned int nx_rdp_keyboard_get_modifier_flags(nx_rdp_keyboard* keyboard) {

    unsigned int modifier_flags = 0;

    if (nx_rdp_keyboard_is_pressed(keyboard, NX_RDP_KEYSYM_LSHIFT)
            || nx_rdp_keyboard_is_pressed(keyboard, NX_RDP_KEYSYM_RSHIFT))
        modifier_flags |= NX_RDP_KEYMAP_MODIFIER_SHIFT;

    if (nx_rdp_keyboard_is_pressed(keyboard, NX_RDP_KEYSYM_RALT)
            || nx_rdp_keyboard_is_pressed(keyboard, NX_RDP_KEYSYM_ALTGR))
        modifier_flags |= NX_RDP_KEYMAP_MODIFIER_ALTGR;

    if (nx_rdp_keyboard_is_pressed(keyboard, NX_RDP_KEYSYM_LALT)
            && (nx_rdp_keyboard_is_pressed(keyboard, NX_RDP_KEYSYM_RCTRL)
                || nx_rdp_keyboard_is_pressed(keyboard, NX_RDP_KEYSYM_LCTRL)))
        modifier_flags |= NX_RDP_KEYMAP_MODIFIER_ALTGR;

    return modifier_flags;

}

static const nx_rdp_keysym_desc* nx_rdp_keyboard_send_defined_key(nx_rdp_keyboard* keyboard,
        nx_rdp_key* key, const int pressed) {


    const nx_rdp_keysym_desc* keysym_desc = nx_rdp_keyboard_get_definition(keyboard, key);
    if (keysym_desc->scancode == 0)
        return NULL;

    if (pressed) {
        nx_rdp_keyboard_update_locks(keyboard,
                keysym_desc->set_locks,
                keysym_desc->clear_locks);

        nx_rdp_keyboard_update_modifiers(keyboard,
                keysym_desc->set_modifiers,
                keysym_desc->clear_modifiers);
    }

    nx_rdp_send_key_event(keyboard, keysym_desc->scancode,
            keysym_desc->flags, pressed);

    return keysym_desc;

}

static void nx_rdp_keyboard_send_missing_key(nx_rdp_keyboard* keyboard,
        const int keysym) {


    if (!nx_rdp_decompose_keysym(keyboard, keysym))
        return;

    LOG_DEBUG("[rdp] " "Sending keysym 0x%x as "
            "Unicode", keysym);

    int codepoint;
    if (keysym <= 0xFF)
        codepoint = keysym;
    else if (keysym >= 0x1000000)
        codepoint = keysym & 0xFFFFFF;
    else {
        LOG_DEBUG("[rdp] " "Unmapped keysym has no "
                "equivalent unicode value: 0x%x", keysym);
        return;
    }

    nx_rdp_send_unicode_event(keyboard, codepoint);

}

void nx_rdp_keyboard_update_locks(nx_rdp_keyboard* keyboard,
        const unsigned int set_flags, const unsigned int clear_flags) {


    const unsigned int lock_flags = (keyboard->lock_flags | set_flags) & ~clear_flags;

    if (lock_flags != keyboard->lock_flags) {
        nx_rdp_send_synchronize_event(keyboard, lock_flags);
        keyboard->lock_flags = lock_flags;
    }

}

void nx_rdp_keyboard_update_modifiers(nx_rdp_keyboard* keyboard,
        unsigned int set_flags, unsigned int clear_flags) {

    const unsigned int modifier_flags = nx_rdp_keyboard_get_modifier_flags(keyboard);

    clear_flags &= modifier_flags;

    set_flags &= ~modifier_flags;

    if (set_flags & NX_RDP_KEYMAP_MODIFIER_SHIFT) {
        nx_rdp_keyboard_update_keysym(keyboard, NX_RDP_KEYSYM_LSHIFT, 1, NX_RDP_KEY_SOURCE_SYNTHETIC);
    }
    else if (clear_flags & NX_RDP_KEYMAP_MODIFIER_SHIFT) {
        nx_rdp_keyboard_update_keysym(keyboard, NX_RDP_KEYSYM_LSHIFT, 0, NX_RDP_KEY_SOURCE_SYNTHETIC);
        nx_rdp_keyboard_update_keysym(keyboard, NX_RDP_KEYSYM_RSHIFT, 0, NX_RDP_KEY_SOURCE_SYNTHETIC);
    }

    if (set_flags & NX_RDP_KEYMAP_MODIFIER_ALTGR) {
        nx_rdp_keyboard_update_keysym(keyboard, NX_RDP_KEYSYM_ALTGR, 1, NX_RDP_KEY_SOURCE_SYNTHETIC);
    }
    else if (clear_flags & NX_RDP_KEYMAP_MODIFIER_ALTGR) {
        nx_rdp_keyboard_update_keysym(keyboard, NX_RDP_KEYSYM_ALTGR, 0, NX_RDP_KEY_SOURCE_SYNTHETIC);
        nx_rdp_keyboard_update_keysym(keyboard, NX_RDP_KEYSYM_LALT, 0, NX_RDP_KEY_SOURCE_SYNTHETIC);
        nx_rdp_keyboard_update_keysym(keyboard, NX_RDP_KEYSYM_RALT, 0, NX_RDP_KEY_SOURCE_SYNTHETIC);
        nx_rdp_keyboard_update_keysym(keyboard, NX_RDP_KEYSYM_LCTRL, 0, NX_RDP_KEY_SOURCE_SYNTHETIC);
        nx_rdp_keyboard_update_keysym(keyboard, NX_RDP_KEYSYM_RCTRL, 0, NX_RDP_KEY_SOURCE_SYNTHETIC);
    }

}

int nx_rdp_keyboard_update_keysym(nx_rdp_keyboard* keyboard,
        const int keysym, const int pressed, const nx_rdp_key_source source) {

    if (!keyboard->synchronized) {


        nx_rdp_send_synchronize_event(keyboard, keyboard->lock_flags);
        keyboard->synchronized = 1;

    }

    nx_rdp_key* key = nx_rdp_keyboard_get_key(keyboard, keysym);

    if (source == NX_RDP_KEY_SOURCE_CLIENT && key != NULL) {
        if (pressed && !key->user_pressed) {
            keyboard->user_pressed_keys++;
            key->user_pressed = 1;
        }
        else if (!pressed && key->user_pressed) {
            keyboard->user_pressed_keys--;
            key->user_pressed = 0;
        }
    }

    if (key == NULL || (pressed && key->pressed == NULL) || (!pressed && key->pressed != NULL)) {

        if (pressed)
            keyboard->lock_flags ^= nx_rdp_keyboard_lock_flag(keysym);

        const nx_rdp_keysym_desc* definition = NULL;
        if (key != NULL) {
            definition = nx_rdp_keyboard_send_defined_key(keyboard, key, pressed);
            key->pressed = pressed ? definition : NULL;
        }

        if (definition == NULL && pressed) {
            nx_rdp_keyboard_send_missing_key(keyboard, keysym);
        }

    }

    if (source == NX_RDP_KEY_SOURCE_CLIENT && keyboard->user_pressed_keys == 0)
        nx_rdp_keyboard_reset(keyboard);

    return 0;

}

void nx_rdp_keyboard_reset(nx_rdp_keyboard* keyboard) {

    for (unsigned int i = 0; i < keyboard->num_keys; i++) {
        nx_rdp_key* key = &keyboard->keys[i];
        if (key->pressed != NULL)
            nx_rdp_keyboard_update_keysym(keyboard, key->pressed->keysym, 0,
                    NX_RDP_KEY_SOURCE_SYNTHETIC);
    }

}

void nx_rdp_keyboard_set_lock_flags(nx_rdp_keyboard* keyboard, const unsigned int flags) {
    keyboard->lock_flags = flags;
}
