#include "test.h"
#include "fluidsynth.h"
#include "fluidsynth_priv.h"
#include "fluid_synth.h"
#include "fluid_voice.h"

/* Verify the MTS tuning state snapshot API.
 *
 * The snapshot must distinguish three layers:
 *   - the scale tables that are defined (bank/program + 128 absolute cents),
 *   - the scale each MIDI channel currently selects,
 *   - the tuning pitch every sounding note actually uses.
 * The last layer has to honor the realtime "apply" flag of the tuning calls
 * and must never fold pitch bend or other modulation into the reported cents.
 */

static int approx(double a, double b)
{
    double d = a - b;
    return d < 0.0001 && d > -0.0001;
}

static fluid_tuning_snapshot_t *snapshot_or_die(fluid_synth_t *synth)
{
    fluid_tuning_snapshot_t *snapshot = fluid_synth_get_tuning_snapshot(synth);
    TEST_ASSERT(snapshot != NULL);
    return snapshot;
}

/* Find the single captured voice playing the given channel and key. */
static int find_voice(const fluid_tuning_snapshot_t *snapshot, int chan, int key,
                      double *pitch, int *actual_key)
{
    int i, count = fluid_tuning_snapshot_get_voice_count(snapshot);

    for(i = 0; i < count; i++)
    {
        int vchan, vkey;

        TEST_SUCCESS(fluid_tuning_snapshot_get_voice(snapshot, i, &vchan, &vkey,
                     actual_key, pitch, NULL));

        if(vchan == chan && vkey == key)
        {
            return TRUE;
        }
    }

    return FALSE;
}

static void test_empty_state(fluid_synth_t *synth)
{
    fluid_tuning_snapshot_t *snapshot;
    int bank, prog, scale_index;
    int i, count, scale_count;
    char name[64];
    double pitch[128];

    snapshot = snapshot_or_die(synth);

    /* The default equal-tempered tuning 0/0 exists. */
    scale_count = fluid_tuning_snapshot_get_scale_count(snapshot);
    TEST_ASSERT(scale_count >= 1);

    /* Every channel is bound to tuning 0/0 by default and resolves to a scale. */
    count = fluid_tuning_snapshot_get_channel_count(snapshot);
    TEST_ASSERT(count == fluid_synth_count_midi_channels(synth));

    for(i = 0; i < count; i++)
    {
        TEST_SUCCESS(fluid_tuning_snapshot_get_channel(snapshot, i, &bank, &prog, &scale_index));
        TEST_ASSERT(bank == 0);
        TEST_ASSERT(prog == 0);
        TEST_ASSERT(scale_index >= 0 && scale_index < scale_count);
    }

    /* The referenced scale is equal temperament in absolute cents. */
    TEST_SUCCESS(fluid_tuning_snapshot_get_scale(snapshot, 0, &bank, &prog,
                 name, sizeof(name), pitch));
    TEST_ASSERT(bank == 0);
    TEST_ASSERT(prog == 0);
    TEST_ASSERT(name[0] != '\0');

    for(i = 0; i < 128; i++)
    {
        TEST_ASSERT(approx(pitch[i], i * 100.0));
    }

    /* No note is playing yet. */
    TEST_ASSERT(fluid_tuning_snapshot_get_voice_count(snapshot) == 0);

    fluid_tuning_snapshot_free(snapshot);
}

/* A sounding note reports the scale's absolute pitch, unaffected by bend. */
static void test_sounding_voice_pitch(fluid_synth_t *synth)
{
    fluid_tuning_snapshot_t *snapshot;
    double pitch;
    int actual_key;

    TEST_SUCCESS(fluid_synth_noteon(synth, 0, 60, 100));

    snapshot = snapshot_or_die(synth);
    TEST_ASSERT(find_voice(snapshot, 0, 60, &pitch, &actual_key));
    TEST_ASSERT(actual_key == 60);
    TEST_ASSERT(approx(pitch, 6000.0));
    fluid_tuning_snapshot_free(snapshot);

    /* Pitch bend changes what is heard but not the MTS scale pitch. */
    TEST_SUCCESS(fluid_synth_pitch_bend(synth, 0, 16383));

    snapshot = snapshot_or_die(synth);
    TEST_ASSERT(find_voice(snapshot, 0, 60, &pitch, &actual_key));
    TEST_ASSERT(approx(pitch, 6000.0));
    fluid_tuning_snapshot_free(snapshot);

    TEST_SUCCESS(fluid_synth_pitch_bend(synth, 0, 8192));
}

/* Replacing a single key with apply=FALSE keeps sounding notes at the old pitch,
 * while the scale table immediately shows the new definition. */
static void test_tune_notes_not_applied(fluid_synth_t *synth)
{
    fluid_tuning_snapshot_t *snapshot;
    const int key = 60;
    const double new_pitch = 6100.0;
    double pitch;
    int actual_key;
    int scale_count, i, bank, prog;
    double scale_pitch[128];
    int found = FALSE;

    snapshot = snapshot_or_die(synth);
    TEST_ASSERT(find_voice(snapshot, 0, 60, &pitch, &actual_key));
    TEST_ASSERT(approx(pitch, 6000.0));
    fluid_tuning_snapshot_free(snapshot);

    TEST_SUCCESS(fluid_synth_tune_notes(synth, 0, 0, 1, &key, &new_pitch, FALSE));

    snapshot = snapshot_or_die(synth);

    /* The scale definition already carries 6100 cents for key 60. */
    scale_count = fluid_tuning_snapshot_get_scale_count(snapshot);

    for(i = 0; i < scale_count; i++)
    {
        TEST_SUCCESS(fluid_tuning_snapshot_get_scale(snapshot, i, &bank, &prog,
                     NULL, 0, scale_pitch));

        if(bank == 0 && prog == 0)
        {
            TEST_ASSERT(approx(scale_pitch[60], new_pitch));
            found = TRUE;
        }
    }

    TEST_ASSERT(found);

    /* But the sounding voice was not retuned: it keeps its old pitch. */
    TEST_ASSERT(find_voice(snapshot, 0, 60, &pitch, &actual_key));
    TEST_ASSERT(approx(pitch, 6000.0));

    fluid_tuning_snapshot_free(snapshot);
}

/* Replacing a whole scale with apply=FALSE likewise leaves sounding notes
 * untouched, while the scale table in the snapshot shows the new values. */
static void test_replace_scale_not_applied(fluid_synth_t *synth)
{
    fluid_tuning_snapshot_t *snapshot;
    double replacement[128];
    double scale_pitch[128];
    double pitch;
    int actual_key;
    int i, bank, prog;
    int found = FALSE;

    TEST_SUCCESS(fluid_synth_noteon(synth, 0, 72, 100));

    snapshot = snapshot_or_die(synth);
    TEST_ASSERT(find_voice(snapshot, 0, 72, &pitch, &actual_key));
    TEST_ASSERT(approx(pitch, 7200.0));
    fluid_tuning_snapshot_free(snapshot);

    for(i = 0; i < 128; i++)
    {
        replacement[i] = i * 100.0 + 40.0;
    }

    TEST_SUCCESS(fluid_synth_activate_key_tuning(synth, 0, 0, "replacement",
                 replacement, FALSE));

    snapshot = snapshot_or_die(synth);

    /* The definition is new... */
    for(i = 0; i < fluid_tuning_snapshot_get_scale_count(snapshot); i++)
    {
        TEST_SUCCESS(fluid_tuning_snapshot_get_scale(snapshot, i, &bank, &prog,
                     NULL, 0, scale_pitch));

        if(bank == 0 && prog == 0)
        {
            TEST_ASSERT(approx(scale_pitch[72], replacement[72]));
            found = TRUE;
        }
    }

    TEST_ASSERT(found);

    /* ...but the sounding note kept the pitch it started with. */
    TEST_ASSERT(find_voice(snapshot, 0, 72, &pitch, &actual_key));
    TEST_ASSERT(approx(pitch, 7200.0));

    fluid_tuning_snapshot_free(snapshot);
    TEST_SUCCESS(fluid_synth_noteoff(synth, 0, 72));
}

/* The same replacement with apply=TRUE retunes the sounding voice. */
static void test_tune_notes_applied(fluid_synth_t *synth)
{
    fluid_tuning_snapshot_t *snapshot;
    const int key = 60;
    const double new_pitch = 6250.0;
    double pitch;
    int actual_key;

    TEST_SUCCESS(fluid_synth_tune_notes(synth, 0, 0, 1, &key, &new_pitch, TRUE));

    snapshot = snapshot_or_die(synth);
    TEST_ASSERT(find_voice(snapshot, 0, 60, &pitch, &actual_key));
    TEST_ASSERT(approx(pitch, new_pitch));
    fluid_tuning_snapshot_free(snapshot);
}

/* A channel can select another scale; the snapshot sees the binding and the
 * table, and the notes it subsequently plays use it. */
static void test_channel_selection(fluid_synth_t *synth)
{
    fluid_tuning_snapshot_t *snapshot;
    double scale_pitch[128];
    double pitch;
    int actual_key;
    int bank, prog, scale_index;
    int count, i;
    int matched_scale = -1;

    for(i = 0; i < 128; i++)
    {
        scale_pitch[i] = i * 100.0 + 50.0 + (double)i; /* deliberately not equal temperament */
    }

    TEST_SUCCESS(fluid_synth_activate_key_tuning(synth, 3, 7, "editor", scale_pitch, FALSE));
    TEST_SUCCESS(fluid_synth_noteoff(synth, 0, 60));

    snapshot = snapshot_or_die(synth);
    count = fluid_tuning_snapshot_get_scale_count(snapshot);
    TEST_ASSERT(count >= 1);

    for(i = 0; i < count; i++)
    {
        double values[128];
        char name[64];

        TEST_SUCCESS(fluid_tuning_snapshot_get_scale(snapshot, i, &bank, &prog,
                     name, sizeof(name), values));

        if(bank == 3 && prog == 7)
        {
            TEST_ASSERT(name[0] == 'e');
            TEST_ASSERT(approx(values[60], scale_pitch[60]));
            matched_scale = i;
        }
    }

    TEST_ASSERT(matched_scale >= 0);
    fluid_tuning_snapshot_free(snapshot);

    /* Bind channel 1 to the new scale. */
    TEST_SUCCESS(fluid_synth_activate_tuning(synth, 1, 3, 7, FALSE));

    snapshot = snapshot_or_die(synth);
    TEST_SUCCESS(fluid_tuning_snapshot_get_channel(snapshot, 1, &bank, &prog, &scale_index));
    TEST_ASSERT(bank == 3);
    TEST_ASSERT(prog == 7);
    /* The binding must resolve to the very entry that carries this scale,
     * whose pitch values we verified above. */
    TEST_ASSERT(scale_index == matched_scale);
    TEST_SUCCESS(fluid_tuning_snapshot_get_scale(snapshot, scale_index, &bank, &prog,
                 NULL, 0, scale_pitch));
    TEST_ASSERT(bank == 3);
    TEST_ASSERT(prog == 7);
    fluid_tuning_snapshot_free(snapshot);

    TEST_SUCCESS(fluid_synth_noteon(synth, 1, 60, 100));

    snapshot = snapshot_or_die(synth);
    TEST_ASSERT(find_voice(snapshot, 1, 60, &pitch, &actual_key));
    TEST_ASSERT(approx(pitch, scale_pitch[60]));
    fluid_tuning_snapshot_free(snapshot);

    TEST_SUCCESS(fluid_synth_noteoff(synth, 1, 60));
    TEST_SUCCESS(fluid_synth_deactivate_tuning(synth, 1, FALSE));

    /* A deactivated channel reports no bound scale and no bank/program. */
    snapshot = snapshot_or_die(synth);
    TEST_SUCCESS(fluid_tuning_snapshot_get_channel(snapshot, 1, &bank, &prog, &scale_index));
    TEST_ASSERT(bank == -1);
    TEST_ASSERT(prog == -1);
    TEST_ASSERT(scale_index == -1);
    fluid_tuning_snapshot_free(snapshot);

}

/* Replacing the shared default scale 0/0 updates the definition and all
 * channels that were bound to it, and the scale index keeps resolving. */
static void test_replace_shared_scale(fluid_synth_t *synth)
{
    fluid_tuning_snapshot_t *snapshot;
    double scale_pitch[128];
    double values[128];
    double pitch;
    int actual_key;
    int bank, prog, scale_index;
    int count, i;
    int chan_count;
    int scale_entry = -1;

    /* Deactivated channels stay unbound when the table is replaced. */
    TEST_SUCCESS(fluid_synth_deactivate_tuning(synth, 2, FALSE));

    for(i = 0; i < 128; i++)
    {
        scale_pitch[i] = i * 100.0 + 25.0;
    }

    TEST_SUCCESS(fluid_synth_activate_key_tuning(synth, 0, 0, "replaced", scale_pitch, TRUE));

    snapshot = snapshot_or_die(synth);
    count = fluid_tuning_snapshot_get_scale_count(snapshot);

    for(i = 0; i < count; i++)
    {
        TEST_SUCCESS(fluid_tuning_snapshot_get_scale(snapshot, i, &bank, &prog,
                     NULL, 0, values));

        if(bank == 0 && prog == 0)
        {
            TEST_ASSERT(approx(values[60], scale_pitch[60]));
            scale_entry = i;
        }
    }

    TEST_ASSERT(scale_entry >= 0);

    /* Every still-bound channel points at the replaced scale entry. */
    chan_count = fluid_tuning_snapshot_get_channel_count(snapshot);

    for(i = 0; i < chan_count; i++)
    {
        TEST_SUCCESS(fluid_tuning_snapshot_get_channel(snapshot, i, &bank, &prog, &scale_index));

        if(i == 1 || i == 2)
        {
            /* Deactivated by the channel-selection test above or just now. */
            TEST_ASSERT(scale_index == -1);
            continue;
        }

        TEST_ASSERT(bank == 0);
        TEST_ASSERT(prog == 0);
        TEST_ASSERT(scale_index == scale_entry);
    }

    fluid_tuning_snapshot_free(snapshot);

    /* A note started after the replacement uses the new scale. Use a key that
     * no earlier test left sounding, so find_voice() is unambiguous. */
    TEST_SUCCESS(fluid_synth_all_sounds_off(synth, -1));
    TEST_SUCCESS(fluid_synth_noteon(synth, 0, 67, 100));

    snapshot = snapshot_or_die(synth);
    TEST_ASSERT(find_voice(snapshot, 0, 67, &pitch, &actual_key));
    TEST_ASSERT(approx(pitch, scale_pitch[67]));
    fluid_tuning_snapshot_free(snapshot);

    TEST_SUCCESS(fluid_synth_noteoff(synth, 0, 67));
}

/* An earlier snapshot must not change when tuning state changes later. */
static void test_snapshot_is_frozen(fluid_synth_t *synth)
{
    fluid_tuning_snapshot_t *before, *after;
    const int key = 62;
    /* The previous test replaced scale 0/0 with key*100 + 25 cents. */
    const double pitch_before = 6225.0;
    const double pitch_after = 6300.0;
    double pitch;
    int actual_key;
    int scale_count;
    int i, bank, prog;
    double scale_pitch[128];
    int saw_before;

    TEST_SUCCESS(fluid_synth_noteon(synth, 0, 62, 100));
    before = snapshot_or_die(synth);

    TEST_SUCCESS(fluid_synth_tune_notes(synth, 0, 0, 1, &key, &pitch_after, TRUE));

    after = snapshot_or_die(synth);

    /* The old snapshot still holds the pitch value from capture time. */
    TEST_ASSERT(find_voice(before, 0, 62, &pitch, &actual_key));
    TEST_ASSERT(approx(pitch, pitch_before));

    /* The new snapshot reflects the later edit. */
    TEST_ASSERT(find_voice(after, 0, 62, &pitch, &actual_key));
    TEST_ASSERT(approx(pitch, pitch_after));

    /* Freeing the later snapshot does not disturb the earlier one. */
    fluid_tuning_snapshot_free(after);

    TEST_ASSERT(find_voice(before, 0, 62, &pitch, &actual_key));
    TEST_ASSERT(approx(pitch, pitch_before));

    /* The scales captured in the old snapshot still carry the old value. */
    saw_before = FALSE;
    scale_count = fluid_tuning_snapshot_get_scale_count(before);

    for(i = 0; i < scale_count; i++)
    {
        TEST_SUCCESS(fluid_tuning_snapshot_get_scale(before, i, &bank, &prog, NULL, 0, scale_pitch));

        if(bank == 0 && prog == 0)
        {
            TEST_ASSERT(approx(scale_pitch[62], pitch_before));
            saw_before = TRUE;
        }
    }

    TEST_ASSERT(saw_before);

    fluid_tuning_snapshot_free(before);
    TEST_SUCCESS(fluid_synth_noteoff(synth, 0, 62));
}

/* Taking snapshots must not alter playback state. */
static void test_query_is_readonly(fluid_synth_t *synth)
{
    int active_before, active_after;
    int i;

    TEST_SUCCESS(fluid_synth_noteon(synth, 0, 64, 100));
    active_before = fluid_synth_get_active_voice_count(synth);

    for(i = 0; i < 8; i++)
    {
        fluid_tuning_snapshot_t *snapshot = snapshot_or_die(synth);
        TEST_ASSERT(fluid_tuning_snapshot_get_voice_count(snapshot) > 0);
        fluid_tuning_snapshot_free(snapshot);
    }

    active_after = fluid_synth_get_active_voice_count(synth);
    TEST_ASSERT(active_before == active_after);

    TEST_SUCCESS(fluid_synth_noteoff(synth, 0, 64));
}

static void test_invalid_arguments(fluid_synth_t *synth)
{
    double pitch;
    int bank;

    TEST_ASSERT(fluid_synth_get_tuning_snapshot(NULL) == NULL);

    TEST_ASSERT(fluid_tuning_snapshot_get_scale(NULL, 0, NULL, NULL, NULL, 0, NULL) == FLUID_FAILED);
    TEST_ASSERT(fluid_tuning_snapshot_get_channel(NULL, 0, NULL, NULL, NULL) == FLUID_FAILED);
    TEST_ASSERT(fluid_tuning_snapshot_get_voice(NULL, 0, NULL, NULL, NULL, NULL, NULL) == FLUID_FAILED);

    TEST_ASSERT(fluid_tuning_snapshot_get_scale_count(NULL) == 0);
    TEST_ASSERT(fluid_tuning_snapshot_get_channel_count(NULL) == 0);
    TEST_ASSERT(fluid_tuning_snapshot_get_voice_count(NULL) == 0);

    {
        fluid_tuning_snapshot_t *snapshot = snapshot_or_die(synth);

        TEST_ASSERT(fluid_tuning_snapshot_get_scale(snapshot, -1, NULL, NULL, NULL, 0, NULL) == FLUID_FAILED);
        TEST_ASSERT(fluid_tuning_snapshot_get_scale(snapshot, fluid_tuning_snapshot_get_scale_count(snapshot),
                    NULL, NULL, NULL, 0, NULL) == FLUID_FAILED);
        TEST_ASSERT(fluid_tuning_snapshot_get_channel(snapshot, -1, NULL, NULL, NULL) == FLUID_FAILED);
        TEST_ASSERT(fluid_tuning_snapshot_get_voice(snapshot, -1, NULL, NULL, NULL, NULL, NULL) == FLUID_FAILED);

        /* Name length too small to even hold a terminator. */
        TEST_ASSERT(fluid_tuning_snapshot_get_scale(snapshot, 0, NULL, NULL, (char *)&bank, 0, NULL) == FLUID_FAILED);

        /* NULL pitch output is fine. */
        TEST_ASSERT(fluid_tuning_snapshot_get_scale(snapshot, 0, NULL, NULL, NULL, 0, NULL) == FLUID_OK);
        (void)pitch;

        fluid_tuning_snapshot_free(snapshot);
    }

    /* Freeing NULL is a no-op. */
    fluid_tuning_snapshot_free(NULL);
}

int main(void)
{
    fluid_settings_t *settings;
    fluid_synth_t *synth;
    int sfont_id;

    TEST_DISABLE_STDOUT_BUFFERING();

    settings = new_fluid_settings();
    TEST_ASSERT(settings != NULL);

    TEST_ASSERT(fluid_settings_setint(settings, "synth.reverb.active", 0) == FLUID_OK);
    TEST_ASSERT(fluid_settings_setint(settings, "synth.chorus.active", 0) == FLUID_OK);

    synth = new_fluid_synth(settings);
    TEST_ASSERT(synth != NULL);

    sfont_id = fluid_synth_sfload(synth, TEST_SOUNDFONT, 1);
    TEST_ASSERT(sfont_id != FLUID_FAILED);

    test_empty_state(synth);
    test_sounding_voice_pitch(synth);
    test_tune_notes_not_applied(synth);
    test_replace_scale_not_applied(synth);
    test_tune_notes_applied(synth);
    test_channel_selection(synth);
    test_replace_shared_scale(synth);
    test_snapshot_is_frozen(synth);
    test_query_is_readonly(synth);
    test_invalid_arguments(synth);

    delete_fluid_synth(synth);
    delete_fluid_settings(settings);

    return EXIT_SUCCESS;
}
