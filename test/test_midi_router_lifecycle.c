/* FluidSynth - A Software Synthesizer
 *
 * Copyright (C) 2026
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public License
 * as published by the Free Software Foundation; either version 2.1 of
 * the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see
 * <https://www.gnu.org/licenses/>.
 */

/*
 * MIDI router rule lifecycle tests.
 *
 * Scenario: while a performance is running the keyboard split / transposition
 * rules can be withdrawn (fluid_midi_router_clear_rules() /
 * fluid_midi_router_set_default_rules()) or replaced.  Note events that have
 * already been emitted must still be terminated through the routing that
 * produced them, whereas new performances must follow the rules currently in
 * force.
 *
 * Expected values are derived purely from:
 *   - the transformation declared by each router rule:
 *       destination channel = chan_mul * in_channel + chan_add,
 *       destination key     = par1_mul * in_key     + par1_add,
 *   - MIDI event semantics: a NOTE_ON opens a voice on (channel, key) and that
 *     voice can only be closed by a NOTE_OFF on the identical (channel, key).
 *
 * The complete emitted event sequence is interpreted event by event.  An equal
 * event count is never accepted as proof of correct pairing: a NOTE_OFF that
 * closes the wrong (channel, key), a missing release, or a retired rule that
 * keeps emitting are all caught by the open/close voice model and the exact
 * per-event assertions below.
 */

#include <string.h>

#include "test.h"
#include "fluidsynth.h"
#include "fluid_midi.h"

/* A deep copy of one event that the router delivered to its output callback. */
typedef struct
{
    int type;
    int channel;
    int param1; /* key for NOTE_ON / NOTE_OFF */
    int param2; /* velocity for NOTE_ON / NOTE_OFF */
} recorded_event_t;

#define MAX_RECORDED_EVENTS 256

typedef struct
{
    recorded_event_t events[MAX_RECORDED_EVENTS];
    int count;
} event_recorder_t;

/* Router output callback: copies the generated event, because the router
 * reuses the same stack event object for every generated event. */
static int
record_event(void *data, fluid_midi_event_t *event)
{
    event_recorder_t *rec = data;

    TEST_ASSERT(rec->count < MAX_RECORDED_EVENTS);

    rec->events[rec->count].type = fluid_midi_event_get_type(event);
    rec->events[rec->count].channel = fluid_midi_event_get_channel(event);
    rec->events[rec->count].param1 = fluid_midi_event_get_key(event);
    rec->events[rec->count].param2 = fluid_midi_event_get_velocity(event);
    rec->count++;
    return FLUID_OK;
}

static void
recorder_reset(event_recorder_t *rec)
{
    rec->count = 0;
}

/* Build a note rule whose channel window accepts every input channel (the
 * unity default window) and collapses it onto a fixed destination channel,
 * while transposing the note number (par1).  par2 (velocity) stays unity. */
static fluid_midi_router_rule_t *
make_note_rule(int dest_channel, float key_mul, int key_add)
{
    fluid_midi_router_rule_t *rule = new_fluid_midi_router_rule();
    TEST_ASSERT(rule != NULL);

    /* All input channels collapse onto dest_channel: mul = 0, add = dest. */
    fluid_midi_router_rule_set_chan(rule, 0, 999999, 0.0f, dest_channel);

    /* Key transformation declared by the rule: key_out = key_mul*key_in + add. */
    fluid_midi_router_rule_set_param1(rule, 0, 999999, key_mul, key_add);

    /* Velocity window/scale stay at unity, so output velocity == input. */
    fluid_midi_router_rule_set_param2(rule, 0, 999999, 1.0f, 0);

    return rule;
}

/* Feed one NOTE_ON or NOTE_OFF into the router. */
static void
send_note(fluid_midi_router_t *router, int type, int channel, int key,
          int velocity)
{
    fluid_midi_event_t *event = new_fluid_midi_event();
    TEST_ASSERT(event != NULL);
    TEST_SUCCESS(fluid_midi_event_set_type(event, type));
    TEST_SUCCESS(fluid_midi_event_set_channel(event, channel));
    TEST_SUCCESS(fluid_midi_event_set_key(event, key));
    TEST_SUCCESS(fluid_midi_event_set_velocity(event, velocity));
    TEST_SUCCESS(fluid_midi_router_handle_midi_event(router, event));
    delete_fluid_midi_event(event);
}

/* Assert the recorded event at @index has exactly the given meaning. */
static void
assert_event(const event_recorder_t *rec, int index, int type, int channel,
             int key, int velocity)
{
    const recorded_event_t *ev;

    TEST_ASSERT(index >= 0 && index < rec->count);
    ev = &rec->events[index];

    TEST_ASSERT(ev->type == type);
    TEST_ASSERT(ev->channel == channel);
    TEST_ASSERT(ev->param1 == key);
    TEST_ASSERT(ev->param2 == velocity);
}

/* Assert that the events at @on_index and @off_index form one note lifecycle:
 * a NOTE_ON and a NOTE_OFF on the identical destination channel and key. */
static void
assert_pair_matches(const event_recorder_t *rec, int on_index, int off_index)
{
    TEST_ASSERT(rec->events[on_index].type == NOTE_ON);
    TEST_ASSERT(rec->events[off_index].type == NOTE_OFF);
    TEST_ASSERT(rec->events[on_index].channel == rec->events[off_index].channel);
    TEST_ASSERT(rec->events[on_index].param1 == rec->events[off_index].param1);
}

/* Interpret a whole recorded sequence as MIDI note traffic using the open/close
 * voice model.
 *
 * Every NOTE_ON must open a (channel, key) voice that is not already open;
 * every NOTE_OFF must close a voice that is currently open on the identical
 * channel and key; at the end no voice may remain open.  This checks the
 * meaning of the sequence rather than its length, so a swapped or a missing
 * release is caught even if the total event count happens to match. */
static void
assert_notes_balanced(const event_recorder_t *rec)
{
    /* open[channel][key] != 0 means a generated NOTE_ON is still held. */
    char open[MAX_NUMBER_OF_CHANNELS][128];
    int i, ch, key;

    memset(open, 0, sizeof(open));

    for(i = 0; i < rec->count; i++)
    {
        const recorded_event_t *ev = &rec->events[i];

        TEST_ASSERT(ev->channel >= 0 && ev->channel < MAX_NUMBER_OF_CHANNELS);
        TEST_ASSERT(ev->param1 >= 0 && ev->param1 < 128);

        ch = ev->channel;
        key = ev->param1;

        if(ev->type == NOTE_ON)
        {
            /* Re-opening the same (channel, key) without a release would mean
             * the previous note was never terminated. */
            TEST_ASSERT(open[ch][key] == 0);
            open[ch][key] = 1;
        }
        else
        {
            TEST_ASSERT(ev->type == NOTE_OFF);
            /* The release must target a voice that is actually sounding. */
            TEST_ASSERT(open[ch][key] != 0);
            open[ch][key] = 0;
        }
    }

    /* Every emitted NOTE_ON must have received its paired NOTE_OFF. */
    for(ch = 0; ch < MAX_NUMBER_OF_CHANNELS; ch++)
    {
        for(key = 0; key < 128; key++)
        {
            TEST_ASSERT(open[ch][key] == 0);
        }
    }
}

/*
 * Requirement 1 (clean drain):
 * The rules are withdrawn while a note from the old performance is held.  The
 * retired rule keeps the pending voice alive until its NOTE_OFF arrives, and
 * that release must target the exact (channel, key) of the original NOTE_ON.
 * A subsequently installed rule governs only new performances.
 */
static void
test_withdrawn_rule_keeps_pending_note_pairing(fluid_midi_router_t *router,
        event_recorder_t *rec)
{
    /* Old rule: input ch0 -> output ch1, transpose +12. */
    TEST_SUCCESS(fluid_midi_router_clear_rules(router));
    TEST_SUCCESS(fluid_midi_router_add_rule(router,
                                            make_note_rule(1, 1.0f, 12), FLUID_MIDI_ROUTER_RULE_NOTE));

    recorder_reset(rec);

    /* Old performance: key 60 -> ch1 / key 72 (60+12). */
    send_note(router, NOTE_ON, 0, 60, 100);
    assert_event(rec, 0, NOTE_ON, 1, 72, 100);

    /* Withdraw all rules while the note is held: the old rule becomes waiting.
     * No replacement rule is active yet, so the release has a single owner. */
    TEST_SUCCESS(fluid_midi_router_clear_rules(router));

    /* The end event of the old performance closes the original target. */
    send_note(router, NOTE_OFF, 0, 60, 80);
    TEST_ASSERT(rec->count == 2);
    assert_event(rec, 1, NOTE_OFF, 1, 72, 80);
    assert_pair_matches(rec, 0, 1);

    /* Install the new rule: ch0 -> ch2, transpose -12. */
    TEST_SUCCESS(fluid_midi_router_add_rule(router,
                                            make_note_rule(2, 1.0f, -12), FLUID_MIDI_ROUTER_RULE_NOTE));

    /* A new performance follows the currently effective rule only:
     * key 64 -> ch2 / key 52 (64-12), with no echo from the retired rule. */
    send_note(router, NOTE_ON, 0, 64, 110);
    send_note(router, NOTE_OFF, 0, 64, 90);
    TEST_ASSERT(rec->count == 4);
    assert_event(rec, 2, NOTE_ON, 2, 52, 110);
    assert_event(rec, 3, NOTE_OFF, 2, 52, 90);
    assert_pair_matches(rec, 2, 3);

    /* Whole sequence: two complete, independently paired voices. */
    assert_notes_balanced(rec);
}

/*
 * Requirement 1 (interleaving):
 * The replacement rule is already active when the old note is released.  The
 * complete sequence is asserted event by event:
 *   - the active replacement rule transforms the NOTE_OFF input according to
 *     its own declared mapping,
 *   - the retired (waiting) rule independently emits the release paired with
 *     the NOTE_ON it generated earlier, on the original target.
 * The pairing of the old performance must not be hijacked by the new routing.
 */
static void
test_rule_replacement_preserves_old_note_identity(fluid_midi_router_t *router,
        event_recorder_t *rec)
{
    /* Old rule: ch0 -> ch1, key +12. */
    TEST_SUCCESS(fluid_midi_router_clear_rules(router));
    TEST_SUCCESS(fluid_midi_router_add_rule(router,
                                            make_note_rule(1, 1.0f, 12), FLUID_MIDI_ROUTER_RULE_NOTE));

    recorder_reset(rec);

    /* Old performance opens ch1 / key 72. */
    send_note(router, NOTE_ON, 0, 60, 100);
    assert_event(rec, 0, NOTE_ON, 1, 72, 100);

    /* Replace the rules while the note is held.  New rule: ch0 -> ch2, -12.
     * The old rule stays in the list marked waiting. */
    TEST_SUCCESS(fluid_midi_router_clear_rules(router));
    TEST_SUCCESS(fluid_midi_router_add_rule(router,
                                            make_note_rule(2, 1.0f, -12), FLUID_MIDI_ROUTER_RULE_NOTE));

    /* Release of the old performance yields two generated events, in rule list
     * order (newly added rules are evaluated first):
     *   [1] the active new rule maps the release input to ch2 / key 48,
     *   [2] the waiting old rule maps it to the paired ch1 / key 72. */
    send_note(router, NOTE_OFF, 0, 60, 80);
    TEST_ASSERT(rec->count == 3);
    assert_event(rec, 1, NOTE_OFF, 2, 48, 80);
    assert_event(rec, 2, NOTE_OFF, 1, 72, 80);

    /* The old performance's end event is paired with its own start target,
     * not with the new rule's destination. */
    assert_pair_matches(rec, 0, 2);
    TEST_ASSERT(rec->events[1].channel == 2 && rec->events[1].param1 == 48);

    /* A brand new performance is routed by the new rule alone and forms a
     * complete voice on ch2 / key 52. */
    send_note(router, NOTE_ON, 0, 64, 110);
    send_note(router, NOTE_OFF, 0, 64, 90);
    TEST_ASSERT(rec->count == 5);
    assert_event(rec, 3, NOTE_ON, 2, 52, 110);
    assert_event(rec, 4, NOTE_OFF, 2, 52, 90);
    assert_pair_matches(rec, 3, 4);
}

/*
 * Requirement 1 (default-rule replacement API):
 * fluid_midi_router_set_default_rules() must retire the custom rule the same
 * way: the pending note is released through the old transform while the new
 * unity rule passes the release through unmodified.
 */
static void
test_default_rules_replacement_keeps_pending_pairing(fluid_midi_router_t *router,
        event_recorder_t *rec)
{
    /* Custom rule: ch0 -> ch1, key +12. */
    TEST_SUCCESS(fluid_midi_router_clear_rules(router));
    TEST_SUCCESS(fluid_midi_router_add_rule(router,
                                            make_note_rule(1, 1.0f, 12), FLUID_MIDI_ROUTER_RULE_NOTE));

    recorder_reset(rec);

    send_note(router, NOTE_ON, 0, 60, 100);
    assert_event(rec, 0, NOTE_ON, 1, 72, 100);

    /* Replace by unity default rules while the note is held. */
    TEST_SUCCESS(fluid_midi_router_set_default_rules(router));

    /* [1] unity rule: release passes through unchanged (ch0 / key 60),
     * [2] retired custom rule: paired release on ch1 / key 72. */
    send_note(router, NOTE_OFF, 0, 60, 80);
    TEST_ASSERT(rec->count == 3);
    assert_event(rec, 1, NOTE_OFF, 0, 60, 80);
    assert_event(rec, 2, NOTE_OFF, 1, 72, 80);
    assert_pair_matches(rec, 0, 2);
}

/*
 * Requirement 2 (parallel destinations):
 * One input performance routed to several voices.  Every destination channel
 * and transformed key keeps the start/end relationship of that same
 * performance, and the whole sequence is a set of balanced voices.
 */
static void
test_multiple_destinations_share_note_lifecycle(fluid_midi_router_t *router,
        event_recorder_t *rec)
{
    /* Two note rules matching the same input (rules are prepended, so the
     * second add is evaluated first):
     *   rule A: ch0 -> ch3, key +12  => key 72
     *   rule B: ch0 -> ch4, key +7   => key 67 */
    TEST_SUCCESS(fluid_midi_router_clear_rules(router));
    TEST_SUCCESS(fluid_midi_router_add_rule(router,
                                            make_note_rule(3, 1.0f, 12), FLUID_MIDI_ROUTER_RULE_NOTE));
    TEST_SUCCESS(fluid_midi_router_add_rule(router,
                                            make_note_rule(4, 1.0f, 7), FLUID_MIDI_ROUTER_RULE_NOTE));

    recorder_reset(rec);

    /* NOTE_ON fans out to two generated voices. */
    send_note(router, NOTE_ON, 0, 60, 100);
    TEST_ASSERT(rec->count == 2);
    assert_event(rec, 0, NOTE_ON, 4, 67, 100);
    assert_event(rec, 1, NOTE_ON, 3, 72, 100);

    /* The NOTE_OFF releases both voices on their own channels and keys. */
    send_note(router, NOTE_OFF, 0, 60, 80);
    TEST_ASSERT(rec->count == 4);
    assert_event(rec, 2, NOTE_OFF, 4, 67, 80);
    assert_event(rec, 3, NOTE_OFF, 3, 72, 80);

    /* Each generated voice is closed on the exact target it was opened on. */
    assert_pair_matches(rec, 0, 2);
    assert_pair_matches(rec, 1, 3);
    assert_notes_balanced(rec);
}

/*
 * Requirement 2 (rule end of life, several held notes):
 * A withdrawn rule that still has several notes held must finish every pending
 * release before its lifecycle ends.  Each release is derived from that same
 * rule's transform; only after the last pending note is released may the rule
 * stop participating in routing.
 */
static void
test_withdrawn_rule_drains_all_pending_notes(fluid_midi_router_t *router,
        event_recorder_t *rec)
{
    /* Old rule: ch0 -> ch5, key +12. */
    TEST_SUCCESS(fluid_midi_router_clear_rules(router));
    TEST_SUCCESS(fluid_midi_router_add_rule(router,
                                            make_note_rule(5, 1.0f, 12), FLUID_MIDI_ROUTER_RULE_NOTE));

    recorder_reset(rec);

    /* Two overlapping notes under the old rule. */
    send_note(router, NOTE_ON, 0, 60, 100);
    send_note(router, NOTE_ON, 0, 64, 105);
    TEST_ASSERT(rec->count == 2);
    assert_event(rec, 0, NOTE_ON, 5, 72, 100);
    assert_event(rec, 1, NOTE_ON, 5, 76, 105);

    /* Withdraw the rules while both notes are held.  The old rule is waiting
     * with two pending voices. */
    TEST_SUCCESS(fluid_midi_router_clear_rules(router));

    /* First release: still owned by the waiting rule, original target. */
    send_note(router, NOTE_OFF, 0, 60, 70);
    TEST_ASSERT(rec->count == 3);
    assert_event(rec, 2, NOTE_OFF, 5, 72, 70);
    assert_pair_matches(rec, 0, 2);

    /* Second release: the last pending voice; afterwards the rule's lifecycle
     * is complete. */
    send_note(router, NOTE_OFF, 0, 64, 75);
    TEST_ASSERT(rec->count == 4);
    assert_event(rec, 3, NOTE_OFF, 5, 76, 75);
    assert_pair_matches(rec, 1, 3);
    assert_notes_balanced(rec);

    /* Install a new rule (ch0 -> ch6, key -12).  Further traffic must be
     * governed by it alone, with no echo from the retired rule on ch5. */
    TEST_SUCCESS(fluid_midi_router_add_rule(router,
                                            make_note_rule(6, 1.0f, -12), FLUID_MIDI_ROUTER_RULE_NOTE));

    send_note(router, NOTE_ON, 0, 60, 100);
    send_note(router, NOTE_OFF, 0, 60, 80);
    TEST_ASSERT(rec->count == 6);
    assert_event(rec, 4, NOTE_ON, 6, 48, 100);
    assert_event(rec, 5, NOTE_OFF, 6, 48, 80);
    assert_pair_matches(rec, 4, 5);
    assert_notes_balanced(rec);
}

/*
 * Requirement 2 (multi-voice withdrawal):
 * When the fan-out rules themselves are withdrawn, each retired rule completes
 * the release of the voice it opened before both rules' lifecycles end.
 */
static void
test_withdrawn_fanout_rules_drain_each_voice(fluid_midi_router_t *router,
        event_recorder_t *rec)
{
    /* Same fan-out as above: ch3 / key 72 and ch4 / key 67. */
    TEST_SUCCESS(fluid_midi_router_clear_rules(router));
    TEST_SUCCESS(fluid_midi_router_add_rule(router,
                                            make_note_rule(3, 1.0f, 12), FLUID_MIDI_ROUTER_RULE_NOTE));
    TEST_SUCCESS(fluid_midi_router_add_rule(router,
                                            make_note_rule(4, 1.0f, 7), FLUID_MIDI_ROUTER_RULE_NOTE));

    recorder_reset(rec);

    send_note(router, NOTE_ON, 0, 60, 100);
    TEST_ASSERT(rec->count == 2);
    assert_event(rec, 0, NOTE_ON, 4, 67, 100);
    assert_event(rec, 1, NOTE_ON, 3, 72, 100);

    /* Withdraw both rules while the two voices are held. */
    TEST_SUCCESS(fluid_midi_router_clear_rules(router));

    /* Each waiting rule emits the release of its own voice; neither target may
     * be mixed up with the other rule's destination. */
    send_note(router, NOTE_OFF, 0, 60, 80);
    TEST_ASSERT(rec->count == 4);
    assert_event(rec, 2, NOTE_OFF, 4, 67, 80);
    assert_event(rec, 3, NOTE_OFF, 3, 72, 80);
    assert_pair_matches(rec, 0, 2);
    assert_pair_matches(rec, 1, 3);
    assert_notes_balanced(rec);

    /* After both lifecycles have ended, a new rule alone routes new traffic. */
    TEST_SUCCESS(fluid_midi_router_add_rule(router,
                                            make_note_rule(6, 1.0f, -12), FLUID_MIDI_ROUTER_RULE_NOTE));
    send_note(router, NOTE_ON, 0, 60, 100);
    send_note(router, NOTE_OFF, 0, 60, 80);
    TEST_ASSERT(rec->count == 6);
    assert_event(rec, 4, NOTE_ON, 6, 48, 100);
    assert_event(rec, 5, NOTE_OFF, 6, 48, 80);
    assert_pair_matches(rec, 4, 5);
    assert_notes_balanced(rec);
}

int
main(void)
{
    fluid_settings_t *settings = new_fluid_settings();
    event_recorder_t rec;
    fluid_midi_router_t *router;

    TEST_DISABLE_STDOUT_BUFFERING();

    TEST_ASSERT(settings != NULL);
    rec.count = 0;

    router = new_fluid_midi_router(settings, record_event, &rec);
    TEST_ASSERT(router != NULL);

    test_withdrawn_rule_keeps_pending_note_pairing(router, &rec);
    test_rule_replacement_preserves_old_note_identity(router, &rec);
    test_default_rules_replacement_keeps_pending_pairing(router, &rec);
    test_multiple_destinations_share_note_lifecycle(router, &rec);
    test_withdrawn_rule_drains_all_pending_notes(router, &rec);
    test_withdrawn_fanout_rules_drain_each_voice(router, &rec);

    delete_fluid_midi_router(router);
    delete_fluid_settings(settings);
    return EXIT_SUCCESS;
}
