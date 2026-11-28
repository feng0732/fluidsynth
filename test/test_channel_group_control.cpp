/*
 * Basic channel grouping and sounding control.
 *
 * FluidSynth reorganizes MIDI channels into "basic channel" groups while running.
 * The ownership of performance input follows the currently enabled set of channels,
 * so these tests are derived from the channel-group contract and the MIDI mode
 * semantics (Omni On/Off x Mono/Poly), independently of any particular song:
 *
 * 1. The effective range of a group is derived from its mode.
 *    - Omni On groups span exactly the requested number of channels (val == 0
 *      reaches the end); the MIDI Omni On message always spans every remaining
 *      channel while remembering M for a later Omni Off.
 *    - Omni Off / Mono groups span exactly M channels (M == 0 reaches the end).
 *    - Omni Off / Poly is always a single channel.
 *    Only the currently enabled channels accept performance messages.
 *
 * 2. Once regrouping is complete, the sounding state and the control of the old
 *    group end or move on according to the channel mode contract, while adjacent
 *    independent groups keep playing under their original identity.
 *
 * Every check looks at both the configuration query (fluid_synth_get_basic_channel())
 * and the actual voice / control state. Invalid requests must fail atomically and
 * must not alter any existing playing relationship.
 */

#include "test.h"
#include "fluidsynth.h"
#include "fluid_midi.h"

#include <array>

constexpr int NumChannels = 16;
constexpr int SampleFrames = 256;

/* Queries the group contract of one channel. For every enabled member of a group
 * the query reports the basic channel, the group mode and the group size stored
 * on the basic channel. */
static void check_group(fluid_synth_t *synth, int chan, int exp_basic, int exp_mode, int exp_val)
{
    int basic = -2, mode = -2, val = -2;

    TEST_SUCCESS(fluid_synth_get_basic_channel(synth, chan, &basic, &mode, &val));
    TEST_ASSERT(basic == exp_basic);
    TEST_ASSERT(mode == exp_mode);
    TEST_ASSERT(val == exp_val);
}

/* A disabled channel answers FLUID_FAILED for every part of the group query... */
static void check_disabled_query(fluid_synth_t *synth, int chan)
{
    int basic = -2, mode = -2, val = -2;

    TEST_SUCCESS(fluid_synth_get_basic_channel(synth, chan, &basic, &mode, &val));
    TEST_ASSERT(basic == FLUID_FAILED);
    TEST_ASSERT(mode == FLUID_FAILED);
    TEST_ASSERT(val == FLUID_FAILED);
}

/* ...and rejects every performance message. Pitch bend and a CC query are pure
 * enabled-flag probes that return FLUID_OK on an enabled channel without needing
 * a preset and FLUID_FAILED on a disabled one. A CC write is deliberately not used
 * here: a disabled "global channel" may legally forward it to the next Omni Off /
 * Mono group (see test_global_cc_follows_groups). */
static void check_control(fluid_synth_t *synth, int chan, int enabled)
{
    int cc_val;

    TEST_ASSERT((fluid_synth_pitch_bend(synth, chan, 8192) == FLUID_OK) == (enabled != 0));
    TEST_ASSERT((fluid_synth_get_cc(synth, chan, 7, &cc_val) == FLUID_OK) == (enabled != 0));
}

/* Every member of an enabled group reports the same basic channel identity, mode
 * and stored group size, and accepts performance messages. The actual controllable
 * range is derived from these enabled members rather than from the stored size
 * alone (after the MIDI Omni On message the enabled range spans every remaining
 * channel while the remembered M is kept elsewhere). */
static void check_enabled_members(fluid_synth_t *synth, int first, int last,
                                  int basic, int mode, int stored_val)
{
    for(int chan = first; chan <= last; chan++)
    {
        check_group(synth, chan, basic, mode, stored_val);
        check_control(synth, chan, true);
    }
}

/* Channels outside any enabled group are disabled and own no group information. */
static void check_disabled_range(fluid_synth_t *synth, int first, int last)
{
    for(int chan = first; chan <= last; chan++)
    {
        check_disabled_query(synth, chan);
        check_control(synth, chan, false);
    }
}

static fluid_voice_t *start_voice(fluid_synth_t *synth, fluid_sample_t *sample, int chan)
{
    fluid_voice_t *voice = fluid_synth_alloc_voice(synth, sample, chan, 60, 100);
    TEST_ASSERT(voice != nullptr);
    fluid_synth_start_voice(synth, voice);
    TEST_ASSERT(fluid_voice_is_on(voice));
    return voice;
}

/*
 * 1a. Mode semantics define the effective group range through the configuration API.
 */
static void test_mode_defines_group_range(fluid_synth_t *synth)
{
    /* Omni On / Poly: the requested size is taken verbatim, [0, 3] is enabled */
    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, -1));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 0, FLUID_CHANNEL_MODE_OMNION_POLY, 4));
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNION_POLY, 4);
    check_enabled_members(synth, 0, 3, 0, FLUID_CHANNEL_MODE_OMNION_POLY, 4);
    check_disabled_range(synth, 4, NumChannels - 1);

    /* Omni On / Mono: exactly the requested channels are enabled, the size is stored */
    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, -1));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 0, FLUID_CHANNEL_MODE_OMNION_MONO, 4));
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNION_MONO, 4);
    check_enabled_members(synth, 0, 3, 0, FLUID_CHANNEL_MODE_OMNION_MONO, 4);
    check_disabled_range(synth, 4, NumChannels - 1);

    /* Omni Off / Mono: exactly M channels are enabled, stored size equals the range */
    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, -1));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 0, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4));
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_enabled_members(synth, 0, 3, 0, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_disabled_range(synth, 4, NumChannels - 1);

    /* Omni Off / Mono, M == 0: the range reaches the end of the channel range */
    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, -1));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 0, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 0));
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_MONO, NumChannels);
    check_enabled_members(synth, 0, NumChannels - 1, 0, FLUID_CHANNEL_MODE_OMNIOFF_MONO, NumChannels);

    /* Omni Off / Poly: always a single enabled channel, the requested val is ignored */
    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, -1));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 0, FLUID_CHANNEL_MODE_OMNIOFF_POLY, 4));
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_POLY, 1);
    check_enabled_members(synth, 0, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_POLY, 1);
    check_disabled_range(synth, 1, NumChannels - 1);

    /* A group not starting at zero: val == 0 is clipped at the next basic channel */
    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, -1));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 8, FLUID_CHANNEL_MODE_OMNION_POLY, 2));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 4, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 0));
    check_disabled_range(synth, 0, 3);
    check_group(synth, 4, 4, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_enabled_members(synth, 4, 7, 4, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_group(synth, 8, 8, FLUID_CHANNEL_MODE_OMNION_POLY, 2);
    check_enabled_members(synth, 8, 9, 8, FLUID_CHANNEL_MODE_OMNION_POLY, 2);
    check_disabled_range(synth, 10, NumChannels - 1);
}

/*
 * 1b. The same range contract must hold when groups are changed through the
 *     MIDI mode messages (Omni/Mono/Poly CCs) on a basic channel.
 */
static void test_mode_cc_moves_enabled_set(fluid_synth_t *synth)
{
    TEST_SUCCESS(fluid_synth_system_reset(synth));

    /* Omni Off collapses the default all-channel group to its basic channel only */
    TEST_SUCCESS(fluid_synth_cc(synth, 0, OMNI_OFF, 0));
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_POLY, 1);
    check_enabled_members(synth, 0, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_POLY, 1);
    check_disabled_range(synth, 1, NumChannels - 1);

    /* Mono On with M = 4 grows the enabled set back to the first four channels */
    TEST_SUCCESS(fluid_synth_cc(synth, 0, POLY_OFF, 4));
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_enabled_members(synth, 0, 3, 0, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_disabled_range(synth, 4, NumChannels - 1);

    /* Omni On spans every remaining channel; all channels become controllable */
    TEST_SUCCESS(fluid_synth_cc(synth, 0, OMNI_ON, 0));
    check_enabled_members(synth, 0, NumChannels - 1, 0,
                          FLUID_CHANNEL_MODE_OMNION_MONO, NumChannels);

    /* Omni Off restores the remembered M */
    TEST_SUCCESS(fluid_synth_cc(synth, 0, OMNI_OFF, 0));
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_enabled_members(synth, 0, 3, 0, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_disabled_range(synth, 4, NumChannels - 1);

    /* Poly On collapses an Omni Off group to one channel */
    TEST_SUCCESS(fluid_synth_cc(synth, 0, POLY_ON, 0));
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_POLY, 1);
    check_enabled_members(synth, 0, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_POLY, 1);
    check_disabled_range(synth, 1, NumChannels - 1);

    /* Mode messages are only accepted on the basic channel of the group */
    TEST_ASSERT(fluid_synth_cc(synth, 1, POLY_OFF, 1) == FLUID_FAILED);
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_POLY, 1);
    check_disabled_range(synth, 1, NumChannels - 1);
}

/*
 * 2a. Resetting a group ends its sounding state and frees the channels; an
 *     adjacent independent group keeps playing under its original identity.
 */
static void test_reset_ends_group_and_releases_control(fluid_synth_t *synth, fluid_sample_t *sample)
{
    const fluid_voice_t *v0, *v1, *v4, *v5;

    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, -1));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 0, FLUID_CHANNEL_MODE_OMNION_POLY, 4));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 4, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4));

    v0 = start_voice(synth, sample, 0);
    v1 = start_voice(synth, sample, 1);
    v4 = start_voice(synth, sample, 4);
    v5 = start_voice(synth, sample, 5);

    /* reset only the first group: its notes are released and the channels go dark */
    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, 0));
    TEST_ASSERT(!fluid_voice_is_on(v0));
    TEST_ASSERT(!fluid_voice_is_on(v1));
    check_disabled_range(synth, 0, 3);

    /* the adjacent group is untouched and still owns its channels */
    TEST_ASSERT(fluid_voice_is_on(v4));
    TEST_ASSERT(fluid_voice_is_on(v5));
    check_group(synth, 4, 4, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_enabled_members(synth, 4, 7, 4, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);

    /* the reset group can be rebuilt from a (now disabled) channel and becomes
     * controllable again, while the neighboring group identity stays valid */
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 0, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4));
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_enabled_members(synth, 0, 3, 0, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_group(synth, 4, 4, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_enabled_members(synth, 4, 7, 4, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    TEST_ASSERT(fluid_voice_is_on(v4));
    TEST_ASSERT(fluid_voice_is_on(v5));
}

/*
 * 2b. Changing the mode of an existing group re-groups its channels: per the MIDI
 *     contract all notes of the changed group are ended, and afterwards control
 *     only reaches the new enabled set. Adjacent groups continue to play unchanged.
 */
static void test_mode_change_transfers_control(fluid_synth_t *synth, fluid_sample_t *sample)
{
    const fluid_voice_t *v0, *v1, *v4, *v5;
    const fluid_voice_t *v0_new, *v1_new;

    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, -1));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 0, FLUID_CHANNEL_MODE_OMNION_POLY, 4));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 4, FLUID_CHANNEL_MODE_OMNION_POLY, 4));

    v0 = start_voice(synth, sample, 0);
    v1 = start_voice(synth, sample, 1);
    v4 = start_voice(synth, sample, 4);
    v5 = start_voice(synth, sample, 5);

    /* shrink the first group to its basic channel via MIDI mode messages */
    TEST_SUCCESS(fluid_synth_cc(synth, 0, OMNI_OFF, 0));
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_POLY, 1);
    check_enabled_members(synth, 0, 0, 0, FLUID_CHANNEL_MODE_OMNIOFF_POLY, 1);

    /* the mode change ends every note of the changed group, including the basic channel */
    TEST_ASSERT(!fluid_voice_is_on(v0));
    TEST_ASSERT(!fluid_voice_is_on(v1));
    /* the dropped channel no longer accepts any performance message */
    check_control(synth, 1, false);

    /* the adjacent independent group keeps its identity and keeps playing */
    check_group(synth, 4, 4, FLUID_CHANNEL_MODE_OMNION_POLY, 4);
    check_enabled_members(synth, 4, 7, 4, FLUID_CHANNEL_MODE_OMNION_POLY, 4);
    TEST_ASSERT(fluid_voice_is_on(v4));
    TEST_ASSERT(fluid_voice_is_on(v5));

    /* performance input now belongs to the shrunken group: a new note on the still
     * enabled basic channel plays, while nothing can be started through channel 1 */
    v0_new = start_voice(synth, sample, 0);
    TEST_ASSERT(fluid_voice_is_on(v0_new));
    TEST_ASSERT(fluid_synth_pitch_bend(synth, 1, 8192) == FLUID_FAILED);

    /* grow the group back: control returns over the re-enabled channels,
     * the size is clipped at the next basic channel (channel 4) */
    TEST_SUCCESS(fluid_synth_cc(synth, 0, OMNI_ON, 0));
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNION_POLY, 4);
    check_enabled_members(synth, 0, 3, 0, FLUID_CHANNEL_MODE_OMNION_POLY, 4);
    check_control(synth, 1, true);
    v1_new = start_voice(synth, sample, 1);
    TEST_ASSERT(fluid_voice_is_on(v1_new));

    /* the neighboring group was never part of the regrouping and still plays */
    TEST_ASSERT(fluid_voice_is_on(v4));
    TEST_ASSERT(fluid_voice_is_on(v5));
}

/*
 * 2c. Notes dropped out of the enabled set are released even while the sustain
 *     pedal is held, because the pedal release can never reach a disabled channel.
 */
static void test_regroup_force_releases_sustained_notes(fluid_synth_t *synth, fluid_sample_t *sample)
{
    const fluid_voice_t *held, *playing;

    TEST_SUCCESS(fluid_synth_system_reset(synth));
    TEST_SUCCESS(fluid_synth_cc(synth, 1, 64, 127));

    /* held: note off already received, kept alive by the pedal; playing: key still down */
    held = start_voice(synth, sample, 1);
    playing = start_voice(synth, sample, 2);
    TEST_SUCCESS(fluid_synth_noteoff(synth, 1, 60));
    TEST_ASSERT(!fluid_voice_is_on(held) && fluid_voice_is_sustained(held));
    TEST_ASSERT(fluid_voice_is_on(playing));

    /* shrink the default group to channel 0: channels 1 and 2 leave the enabled set */
    TEST_SUCCESS(fluid_synth_cc(synth, 0, OMNI_OFF, 0));
    check_control(synth, 1, false);
    check_control(synth, 2, false);

    /* the pedal can no longer reach the dropped channels */
    TEST_ASSERT(fluid_synth_cc(synth, 1, 64, 0) == FLUID_FAILED);

    /* the key-down voice is force released; the sustained voice lost the pedal path */
    TEST_ASSERT(!fluid_voice_is_on(playing));
    TEST_ASSERT(!fluid_voice_is_on(held));
    TEST_ASSERT(fluid_voice_is_sustained(held));
}

/*
 * 2d. The MIDI "GLOBAL CONTROLLERS" forwarding follows the regrouping: a CC on a
 *     disabled channel only reaches the next higher Omni Off / Mono basic group.
 */
static void test_global_cc_follows_groups(fluid_synth_t *synth)
{
    int val;

    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, -1));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 1, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 3));

    /* disabled channel 0 forwards to the Omni Off / Mono group starting at 1 */
    TEST_SUCCESS(fluid_synth_cc(synth, 0, 7, 50));
    for(int chan = 1; chan <= 3; chan++)
    {
        TEST_SUCCESS(fluid_synth_get_cc(synth, chan, 7, &val));
        TEST_ASSERT(val == 50);
    }

    /* regroup channel 1 to Omni On / Poly: it no longer accepts forwarded CCs */
    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, 1));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 1, FLUID_CHANNEL_MODE_OMNION_POLY, 3));
    TEST_ASSERT(fluid_synth_cc(synth, 0, 7, 60) == FLUID_FAILED);
    for(int chan = 1; chan <= 3; chan++)
    {
        TEST_SUCCESS(fluid_synth_get_cc(synth, chan, 7, &val));
        TEST_ASSERT(val == 50);
    }

    /* restore the Omni Off / Mono group: forwarding works again */
    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, 1));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 1, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 3));
    TEST_SUCCESS(fluid_synth_cc(synth, 0, 7, 70));
    for(int chan = 1; chan <= 3; chan++)
    {
        TEST_SUCCESS(fluid_synth_get_cc(synth, chan, 7, &val));
        TEST_ASSERT(val == 70);
    }

    /* a disabled channel whose next neighbor is not a basic channel forwards nothing */
    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, -1));
    TEST_ASSERT(fluid_synth_cc(synth, 5, 7, 20) == FLUID_FAILED);
}

/*
 * 3a. Invalid configuration requests fail atomically: neither the group query
 *     nor any currently sounding relationship may change.
 */
static void test_invalid_requests_keep_playing_relationships(fluid_synth_t *synth, fluid_sample_t *sample)
{
    const fluid_voice_t *v1, *v5, *v9;

    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, -1));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 0, FLUID_CHANNEL_MODE_OMNION_POLY, 4));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 4, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 8, FLUID_CHANNEL_MODE_OMNION_POLY, 4));

    v1 = start_voice(synth, sample, 1);
    v5 = start_voice(synth, sample, 5);
    v9 = start_voice(synth, sample, 9);

    /* an existing basic channel cannot be reconfigured through set_basic_channel() */
    TEST_ASSERT(fluid_synth_set_basic_channel(synth, 0, FLUID_CHANNEL_MODE_OMNION_MONO, 4) == FLUID_FAILED);
    /* a new group must not overlap an existing group */
    TEST_ASSERT(fluid_synth_set_basic_channel(synth, 2, FLUID_CHANNEL_MODE_OMNION_MONO, 4) == FLUID_FAILED);
    /* a group must not extend beyond the MIDI channel count */
    TEST_ASSERT(fluid_synth_set_basic_channel(synth, 14, FLUID_CHANNEL_MODE_OMNION_POLY, 4) == FLUID_FAILED);
    /* invalid mode and negative size */
    TEST_ASSERT(fluid_synth_set_basic_channel(synth, 12, FLUID_CHANNEL_MODE_LAST, 1) == FLUID_FAILED);
    TEST_ASSERT(fluid_synth_set_basic_channel(synth, 12, FLUID_CHANNEL_MODE_OMNION_POLY, -1) == FLUID_FAILED);
    /* resetting a channel that is not a basic channel */
    TEST_ASSERT(fluid_synth_reset_basic_channel(synth, 5) == FLUID_FAILED);

    /* the whole group layout must be exactly as configured before the failed calls */
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNION_POLY, 4);
    check_enabled_members(synth, 0, 3, 0, FLUID_CHANNEL_MODE_OMNION_POLY, 4);
    check_group(synth, 4, 4, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_enabled_members(synth, 4, 7, 4, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4);
    check_group(synth, 8, 8, FLUID_CHANNEL_MODE_OMNION_POLY, 4);
    check_enabled_members(synth, 8, 11, 8, FLUID_CHANNEL_MODE_OMNION_POLY, 4);
    check_disabled_range(synth, 12, NumChannels - 1);

    /* and every existing voice keeps playing on its original channel */
    TEST_ASSERT(fluid_voice_is_on(v1));
    TEST_ASSERT(fluid_voice_is_on(v5));
    TEST_ASSERT(fluid_voice_is_on(v9));
}

/*
 * 3b. Parameter validation rejects out-of-range channels and a NULL synth,
 *     and leaves the default single-group setup untouched.
 */
static void test_invalid_arguments(fluid_synth_t *synth)
{
    int basic, mode, val;

    TEST_ASSERT(fluid_synth_get_basic_channel(nullptr, 0, &basic, &mode, &val) == FLUID_FAILED);
    TEST_ASSERT(fluid_synth_get_basic_channel(synth, -1, &basic, &mode, &val) == FLUID_FAILED);
    TEST_ASSERT(fluid_synth_get_basic_channel(synth, NumChannels, &basic, &mode, &val) == FLUID_FAILED);

    TEST_ASSERT(fluid_synth_set_basic_channel(nullptr, 0, FLUID_CHANNEL_MODE_OMNION_POLY, 1) == FLUID_FAILED);
    TEST_ASSERT(fluid_synth_set_basic_channel(synth, -1, FLUID_CHANNEL_MODE_OMNION_POLY, 1) == FLUID_FAILED);
    TEST_ASSERT(fluid_synth_set_basic_channel(synth, NumChannels, FLUID_CHANNEL_MODE_OMNION_POLY, 1) == FLUID_FAILED);

    TEST_ASSERT(fluid_synth_reset_basic_channel(nullptr, 0) == FLUID_FAILED);
    TEST_ASSERT(fluid_synth_reset_basic_channel(synth, NumChannels) == FLUID_FAILED);

    /* nothing may have changed: one default group over all channels */
    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNION_POLY, NumChannels);
    check_enabled_members(synth, 0, NumChannels - 1, 0,
                          FLUID_CHANNEL_MODE_OMNION_POLY, NumChannels);
}

/*
 * 3c. A system reset restores the default single group and disables every custom
 *     group identity. (The immediate voice stop is an asynchronous render-thread
 *     event and therefore not asserted here; the synchronous note release on
 *     regrouping is covered by the tests above.)
 */
static void test_system_reset_restores_default(fluid_synth_t *synth, fluid_sample_t *sample)
{
    const fluid_voice_t *v2, *v9;

    TEST_SUCCESS(fluid_synth_reset_basic_channel(synth, -1));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 2, FLUID_CHANNEL_MODE_OMNIOFF_MONO, 4));
    TEST_SUCCESS(fluid_synth_set_basic_channel(synth, 8, FLUID_CHANNEL_MODE_OMNION_POLY, 4));

    v2 = start_voice(synth, sample, 2);
    v9 = start_voice(synth, sample, 9);
    TEST_ASSERT(fluid_voice_is_on(v2));
    TEST_ASSERT(fluid_voice_is_on(v9));

    TEST_SUCCESS(fluid_synth_system_reset(synth));

    check_group(synth, 0, 0, FLUID_CHANNEL_MODE_OMNION_POLY, NumChannels);
    check_enabled_members(synth, 0, NumChannels - 1, 0,
                          FLUID_CHANNEL_MODE_OMNION_POLY, NumChannels);
    /* the former group identities are gone: every channel now belongs to basic 0 */
    check_group(synth, 2, 0, FLUID_CHANNEL_MODE_OMNION_POLY, NumChannels);
    check_group(synth, 9, 0, FLUID_CHANNEL_MODE_OMNION_POLY, NumChannels);
}

int main(void)
{
    fluid_settings_t *settings = new_fluid_settings();
    fluid_synth_t *synth;
    fluid_sample_t *sample = new_fluid_sample();
    std::array<short, SampleFrames> data = {0};

    TEST_ASSERT(settings != nullptr);
    TEST_ASSERT(sample != nullptr);
    TEST_SUCCESS(fluid_settings_setint(settings, "synth.midi-channels", NumChannels));
    synth = new_fluid_synth(settings);
    TEST_ASSERT(synth != nullptr);

    TEST_SUCCESS(fluid_sample_set_sound_data(sample, data.data(), nullptr, SampleFrames, 44100, 1));
    TEST_SUCCESS(fluid_sample_set_pitch(sample, 60, 0));

    test_invalid_arguments(synth);
    test_mode_defines_group_range(synth);
    test_mode_cc_moves_enabled_set(synth);
    test_reset_ends_group_and_releases_control(synth, sample);
    test_mode_change_transfers_control(synth, sample);
    test_regroup_force_releases_sustained_notes(synth, sample);
    test_global_cc_follows_groups(synth);
    test_invalid_requests_keep_playing_relationships(synth, sample);
    test_system_reset_restores_default(synth, sample);

    delete_fluid_synth(synth);
    delete_fluid_sample(sample);
    delete_fluid_settings(settings);
    return EXIT_SUCCESS;
}
