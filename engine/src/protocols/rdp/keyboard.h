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

#ifndef NX_RDP_KEYBOARD_H
#define NX_RDP_KEYBOARD_H

#include "keymap.h"

#include <freerdp/freerdp.h>

/**
 * The maximum number of distinct keysyms that any particular keyboard may support.
 */
#define NX_RDP_KEYBOARD_MAX_KEYSYMS 1024

/**
 * The maximum number of unique modifier variations that any particular keysym
 * may define. For example, on a US English keyboard, an uppercase "A" may be
 * typed by pressing Shift+A with Caps Lock unset, or by pressing A with Caps
 * Lock set (two variations).
 */
#define NX_RDP_KEY_MAX_DEFINITIONS 4

/**
 * All possible sources of RDP key events tracked by nx_rdp_keyboard.
 */
typedef enum nx_rdp_key_source {

    /**
     * The key event was received directly from a viewer.
     */
    NX_RDP_KEY_SOURCE_CLIENT = 0,

    /**
     * The key event is being synthesized internally within the RDP support.
     */
    NX_RDP_KEY_SOURCE_SYNTHETIC = 1

} nx_rdp_key_source;

typedef struct nx_rdp_keyboard_sink {
    void (*key)(void* data, int scancode, int flags, int pressed);
    void (*unicode)(void* data, int codepoint);
    void (*synchronize)(void* data, UINT32 flags);
} nx_rdp_keyboard_sink;

/**
 * A representation of a single key within the overall local keyboard,
 * including the definition of that key within the RDP server's keymap and
 * whether the key is currently pressed locally.
 */
typedef struct nx_rdp_key {

    /**
     * All definitions of this key within the RDP server's keymap (keyboard
     * layout). Each definition describes which scancode corresponds to this
     * key from the perspective of the RDP server, as well as which other
     * scancodes must be pressed/released for this key to have the desired
     * meaning.
     */
    const nx_rdp_keysym_desc* definitions[NX_RDP_KEY_MAX_DEFINITIONS];

    /**
     * The number of definitions within the definitions array. If this key does
     * not exist within the RDP server's keymap, this will be 0.
     */
    int num_definitions;

    /**
     * The definition of this key that is currently pressed. If this key is not
     * currently pressed, this will be NULL.
     */
    const nx_rdp_keysym_desc* pressed;

    /**
     * Whether this key is currently pressed by the user, and is included among
     * the total tracked by user_pressed_keys within nx_rdp_keyboard.
     */
    int user_pressed;

} nx_rdp_key;

/**
 * The current keyboard state of an RDP session.
 */
typedef struct nx_rdp_keyboard {

    /**
     * The sink that takes the RDP input events of this nx_rdp_keyboard.
     */
    const nx_rdp_keyboard_sink* sink;

    void* sink_data;

    /**
     * The local state of all known lock keys, as a bitwise OR of all RDP lock
     * key flags. Legal flags are KBD_SYNC_SCROLL_LOCK, KBD_SYNC_NUM_LOCK,
     * KBD_SYNC_CAPS_LOCK, and KBD_SYNC_KANA_LOCK.
     */
    UINT32 lock_flags;

    /**
     * Whether the states of remote lock keys (Caps lock, Num lock, etc.) have
     * been synchronized with local lock key states.
     */
    int synchronized;

    /**
     * The number of keys stored within the keys array.
     */
    unsigned int num_keys;

    /**
     * The local state of all keys, as well as the necessary information to
     * translate received keysyms into scancodes or sequences of scancodes for
     * RDP. The state of each key is updated based on received key
     * events, while the information describing the behavior and scancode
     * mapping of each key is populated based on an associated keymap.
     *
     * Keys within this array are in arbitrary order.
     */
    nx_rdp_key keys[NX_RDP_KEYBOARD_MAX_KEYSYMS];

    /**
     * Lookup table into the overall keys array, locating the nx_rdp_key
     * associated with any particular keysym. If a keysym has no corresponding
     * nx_rdp_key within the keys array, its entry within this lookuptable
     * will be NULL.
     *
     * The index of the key for a given keysym is determined based on a
     * simple transformation of the keysym itself. Keysyms between 0x0000 and
     * 0xFFFF inclusive are mapped to 0x00000 through 0x0FFFF, while keysyms
     * between 0x1000000 and 0x100FFFF inclusive (keysyms which are derived
     * from Unicode) are mapped to 0x10000 through 0x1FFFF.
     */
    nx_rdp_key* keys_by_keysym[0x20000];

    /**
     * The total number of keys that the user of the connection is currently
     * holding down. This value indicates only the client-side keyboard state.
     * It DOES NOT indicate the number of keys currently pressed within the RDP
     * server.
     */
    int user_pressed_keys;

} nx_rdp_keyboard;

/**
 * Allocates a new nx_rdp_keyboard which manages the keyboard state of the
 * RDP session behind the given sink. Keyboard events will be
 * dynamically translated from keysym to RDP scancode according to the provided
 * keymap. The returned nx_rdp_keyboard must eventually be freed with
 * nx_rdp_keyboard_free().
 *
 * @param sink
 *     The functions that take the RDP input events the keyboard produces.
 *
 * @param sink_data
 *     Passed to every function of the sink.
 *
 * @param keymap
 *     The keymap which should be used to translate keyboard events.
 *
 * @return
 *     A newly-allocated nx_rdp_keyboard which manages the keyboard state
 *     for the RDP session behind the given sink.
 */
nx_rdp_keyboard* nx_rdp_keyboard_alloc(const nx_rdp_keyboard_sink* sink,
        void* sink_data, const nx_rdp_keymap* keymap);

/**
 * Frees all memory allocated for the given nx_rdp_keyboard. The
 * nx_rdp_keyboard must have been previously allocated via
 * nx_rdp_keyboard_alloc().
 *
 * @param keyboard
 *     The nx_rdp_keyboard instance which should be freed.
 */
void nx_rdp_keyboard_free(nx_rdp_keyboard* keyboard);

/**
 * Returns whether the given keysym is defined for the keyboard layout
 * associated with the given keyboard.
 *
 * @param keyboard
 *     The nx_rdp_keyboard instance to check.
 *
 * @param keysym
 *     The keysym of the key being checked against the keyboard layout of the
 *     given keyboard.
 *
 * @return
 *     Non-zero if the key is explicitly defined within the keyboard layout of
 *     the given keyboard, zero otherwise.
 */
int nx_rdp_keyboard_is_defined(nx_rdp_keyboard* keyboard, int keysym);

/**
 * Returns whether the key having the given keysym is currently pressed.
 *
 * @param keyboard
 *     The nx_rdp_keyboard instance to check.
 *
 * @param keysym
 *     The keysym of the key being checked.
 *
 * @return
 *     Non-zero if the key is currently pressed, zero otherwise.
 */
int nx_rdp_keyboard_is_pressed(nx_rdp_keyboard* keyboard, int keysym);

/**
 * Returns the local state of all known modifier keys, as a bitwise OR of the
 * modifier flags used by the keymaps. Alternative methods of producing the
 * effect of certain modifiers, such as holding Ctrl+Alt for AltGr when a
 * dedicated AltGr key is unavailable, are taken into account.
 *
 * @see NX_RDP_KEYMAP_MODIFIER_SHIFT
 * @see NX_RDP_KEYMAP_MODIFIER_ALTGR
 *
 * @param keyboard
 *     The nx_rdp_keyboard associated with the current RDP session.
 *
 * @return
 *     The local state of all known modifier keys.
 */
unsigned int nx_rdp_keyboard_get_modifier_flags(nx_rdp_keyboard* keyboard);

/**
 * Updates the local state of the lock keys (such as Caps lock or Num lock),
 * synchronizing the remote state of those keys if it is expected to differ.
 *
 * @param keyboard
 *     The nx_rdp_keyboard associated with the current RDP session.
 *
 * @param set_flags
 *     The lock key flags which should be set. Legal flags are
 *     KBD_SYNC_SCROLL_LOCK, KBD_SYNC_NUM_LOCK, KBD_SYNC_CAPS_LOCK, and
 *     KBD_SYNC_KANA_LOCK.
 *
 * @param clear_flags
 *     The lock key flags which should be cleared. Legal flags are
 *     KBD_SYNC_SCROLL_LOCK, KBD_SYNC_NUM_LOCK, KBD_SYNC_CAPS_LOCK, and
 *     KBD_SYNC_KANA_LOCK.
 */
void nx_rdp_keyboard_update_locks(nx_rdp_keyboard* keyboard,
        unsigned int set_flags, unsigned int clear_flags);

/**
 * Updates the local state of the modifier keys (such as Shift or AltGr),
 * synchronizing the remote state of those keys if it is expected to differ.
 * Valid modifier flags are defined by keymap.h.
 *
 * @see NX_RDP_KEYMAP_MODIFIER_SHIFT
 * @see NX_RDP_KEYMAP_MODIFIER_ALTGR
 *
 * @param keyboard
 *     The nx_rdp_keyboard associated with the current RDP session.
 *
 * @param set_flags
 *     The modifier key flags which should be set.
 *
 * @param clear_flags
 *     The modifier key flags which should be cleared.
 */
void nx_rdp_keyboard_update_modifiers(nx_rdp_keyboard* keyboard,
        unsigned int set_flags, unsigned int clear_flags);

/**
 * Updates the local state of the given keysym, sending the key events required
 * to replicate that state remotely (on the RDP server). The key events sent
 * will depend on the current keymap.
 *
 * @param keyboard
 *     The nx_rdp_keyboard associated with the current RDP session.
 *
 * @param keysym
 *     The keysym being pressed or released.
 *
 * @param pressed
 *     Zero if the keysym is being released, non-zero otherwise.
 *
 * @param source
 *     The source of the key event represented by this call to
 *     nx_rdp_keyboard_update_keysym().
 *
 * @return
 *     Zero if the keys were successfully sent, non-zero otherwise.
 */
int nx_rdp_keyboard_update_keysym(nx_rdp_keyboard* keyboard,
        int keysym, int pressed, nx_rdp_key_source source);

/**
 * Releases all currently pressed keys, sending key release events to the RDP
 * server as necessary. Lock states (Caps Lock, etc.) are not affected.
 *
 * @param keyboard
 *     The nx_rdp_keyboard associated with the current RDP session.
 */
void nx_rdp_keyboard_reset(nx_rdp_keyboard* keyboard);

/**
 * Takes over the state of the lock keys that the RDP server reported with a
 * Server Set Keyboard Indicators PDU.
 *
 * @param keyboard
 *     The nx_rdp_keyboard associated with the current RDP session.
 *
 * @param flags
 *     The remote state of all lock keys, as a bitwise OR of all RDP lock key
 *     flags. Legal flags are KBD_SYNC_SCROLL_LOCK, KBD_SYNC_NUM_LOCK,
 *     KBD_SYNC_CAPS_LOCK, and KBD_SYNC_KANA_LOCK.
 */
void nx_rdp_keyboard_set_lock_flags(nx_rdp_keyboard* keyboard, unsigned int flags);

#endif

