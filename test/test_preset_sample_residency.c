/*
 * Residency lifecycle tests for dynamic (on-demand) SoundFont sample loading.
 *
 * With synth.dynamic-sample-loading enabled, a sample's PCM data is kept in
 * memory only while at least one usage relationship still needs it. Two
 * independent kinds of relationship exist and both must be honoured before the
 * data may be released:
 *
 *   - preset residency: a selected or pinned preset demands its samples;
 *   - sounding voices: a voice that is currently playing a sample owns it and
 *     keeps the data alive even after every preset that referenced it has been
 *     deselected or unpinned.
 *
 * When a preset releases a sample that a voice still owns, the sample is not
 * released immediately; the dynamic-loading contract defers the release to the
 * moment the last voice finishes with it (via the sample's FLUID_SAMPLE_DONE
 * notification). Once the last relationship is gone, both the sample data and
 * its sample-cache entry must disappear.
 *
 * Sample-sharing facts of sf2/VintageDreamsWaves-v2.sf2 (derived from the
 * exported layout in sf2/VintageDreamsWaves-v2.sf2.yml):
 *
 *   preset  2 "Simple Square Floot" (bank 0) uses Sq_a1..Sq_a4, one zone each
 *   preset 34 "Square Pop Flute"    (bank 0) uses Sq_a1..Sq_a4, one zone each
 *   preset 42 "Lead Synth 2"        (bank 0) uses Saw_a1..Saw_a4, two zones each
 *   preset 110 "Heavy Square"       (bank 0) uses Saw_a1..Saw_a4 (two zones
 *                                            each) and Sq_a1..Sq_a4 (one zone
 *                                            each)
 *
 * A note at key 60 on any square preset is voice-served by the instrument zone
 * whose key range is 0..69, i.e. by the sample Sq_a1.
 */

#include <string.h>

#include "test.h"
#include "fluidsynth.h"
#include "sfloader/fluid_sfont.h"
#include "sfloader/fluid_defsfont.h"
#include "sfloader/fluid_samplecache.h"
#include "synth/fluid_voice.h"
#include "utils/fluid_list.h"

static const char *const SquareSamples[] = { "Sq_a1", "Sq_a2", "Sq_a3", "Sq_a4" };
static const char *const SawSamples[]    = { "Saw_a1", "Saw_a2", "Saw_a3", "Saw_a4" };

#define N_ELEMENTS(a) (sizeof(a) / sizeof((a)[0]))

static fluid_synth_t *new_dynamic_synth(fluid_settings_t **settings_out, int *sfont_id)
{
    fluid_settings_t *settings = new_fluid_settings();
    fluid_synth_t *synth;

    TEST_ASSERT(settings != NULL);
    TEST_SUCCESS(fluid_settings_setint(settings, "synth.dynamic-sample-loading", 1));
    TEST_SUCCESS(fluid_settings_setint(settings, "synth.reverb.active", 0));
    TEST_SUCCESS(fluid_settings_setint(settings, "synth.chorus.active", 0));

    synth = new_fluid_synth(settings);
    TEST_ASSERT(synth != NULL);

    *sfont_id = fluid_synth_sfload(synth, TEST_SOUNDFONT, 0);
    TEST_ASSERT(*sfont_id != FLUID_FAILED);

    *settings_out = settings;
    return synth;
}

static void delete_dynamic_synth(fluid_synth_t *synth, fluid_settings_t *settings)
{
    delete_fluid_synth(synth);
    delete_fluid_settings(settings);
}

static fluid_defsfont_t *defsfont_for(fluid_synth_t *synth, int sfont_id)
{
    fluid_sfont_t *sfont = fluid_synth_get_sfont_by_id(synth, sfont_id);
    TEST_ASSERT(sfont != NULL);
    return fluid_sfont_get_data(sfont);
}

/* Number of samples of the soundfont whose PCM data is currently resident. */
static int resident_sample_count(fluid_synth_t *synth, int sfont_id)
{
    fluid_defsfont_t *defsfont = defsfont_for(synth, sfont_id);
    fluid_list_t *list;
    int count = 0;

    for(list = defsfont->sample; list; list = fluid_list_next(list))
    {
        fluid_sample_t *sample = fluid_list_get(list);

        if(sample->data != NULL)
        {
            count++;
        }
    }

    return count;
}

static fluid_sample_t *find_sample(fluid_synth_t *synth, int sfont_id, const char *name)
{
    fluid_defsfont_t *defsfont = defsfont_for(synth, sfont_id);
    fluid_list_t *list;

    for(list = defsfont->sample; list; list = fluid_list_next(list))
    {
        fluid_sample_t *sample = fluid_list_get(list);

        if(strcmp(sample->name, name) == 0)
        {
            return sample;
        }
    }

    return NULL;
}

/* A sample is available exactly when its data pointer is non-NULL. */
static void assert_residency(fluid_synth_t *synth, int sfont_id, const char *name,
                             int expect_resident)
{
    fluid_sample_t *sample = find_sample(synth, sfont_id, name);

    TEST_ASSERT(sample != NULL);
    TEST_ASSERT((sample->data != NULL) == (expect_resident != 0));
}

static void assert_group_residency(fluid_synth_t *synth, int sfont_id,
                                   const char *const *names, int count,
                                   int expect_resident)
{
    int i;

    for(i = 0; i < count; i++)
    {
        assert_residency(synth, sfont_id, names[i], expect_resident);
    }
}

/* The global sample cache must hold one entry per distinct resident sample
 * data block: no duplicates from repeated loading and no leaked entries. Pass
 * the number of samples that are expected to be resident. */
static void assert_cache_consistent_with_residency(fluid_synth_t *synth, int sfont_id,
                                                   int expected_resident)
{
    int entries = fluid_samplecache_count_entries();
    int resident = resident_sample_count(synth, sfont_id);

    if(entries != expected_resident || resident != expected_resident)
    {
        fprintf(stderr, "residency mismatch: resident=%d cache=%d expected=%d\n",
                resident, entries, expected_resident);
    }

    TEST_ASSERT(resident == expected_resident);
    TEST_ASSERT(entries == expected_resident);
}

static void render(fluid_synth_t *synth, int frames)
{
    int done = 0;

    while(done < frames)
    {
        int chunk = frames - done;

        if(chunk > 4096)
        {
            chunk = 4096;
        }

        TEST_SUCCESS(fluid_synth_process(synth, chunk, 0, NULL, 0, NULL));
        done += chunk;
    }
}

/* Render until every voice has left the release stage and the synth retired it.
 * Any subsequent API call lets fluid_synth_check_finished_voices() release the
 * samples owned by finished voices. */
static void render_until_silent(fluid_synth_t *synth)
{
    int i;

    for(i = 0; i < 100; i++)
    {
        render(synth, 4096);

        if(fluid_synth_get_active_voice_count(synth) == 0)
        {
            return;
        }
    }

    TEST_ASSERT(fluid_synth_get_active_voice_count(synth) == 0);
}

/* The synth under test is expected to play exactly one voice at this point. */
static fluid_voice_t *single_playing_voice(fluid_synth_t *synth)
{
    fluid_voice_t *voices[4];

    voices[0] = NULL;
    fluid_synth_get_voicelist(synth, voices, 4, -1);

    TEST_ASSERT(voices[0] != NULL);
    TEST_ASSERT(fluid_voice_is_playing(voices[0]));
    TEST_ASSERT(voices[1] == NULL);

    return voices[0];
}

/* The voice must reference the expected sample object, and the rvoice copy that
 * the DSP actually reads must reference it as well. The sample must own a voice
 * reference and its data must be resident. */
static void assert_voice_owns_sample(fluid_voice_t *voice, fluid_sample_t *sample)
{
    TEST_ASSERT(voice->sample == sample);
    TEST_ASSERT(voice->rvoice->dsp.sample == sample);
    TEST_ASSERT(sample->data != NULL);
    TEST_ASSERT(sample->refcount > 0);
}

/* Rendering the held note must still produce non-silent output: the retained
 * voice keeps sounding the sample data that stayed resident. */
static void assert_audible(fluid_synth_t *synth)
{
    enum { FRAMES = 256 };
    float buf[FRAMES * 2];
    int i;
    int nonzero = 0;

    memset(buf, 0, sizeof(buf));
    TEST_SUCCESS(fluid_synth_write_float(synth, FRAMES, buf, 0, 2, buf, 1, 2));

    for(i = 0; i < FRAMES * 2; i++)
    {
        if(buf[i] != 0.0f)
        {
            nonzero++;
        }
    }

    TEST_ASSERT(nonzero > 0);
}


/* ---------------------------------------------------------------------------
 * 1. Shared samples are kept resident by every still-valid pinned preset.
 *
 * Pinning loads a preset's samples. Two presets sharing the same samples must
 * load them only once, and unpinning one of them must not release samples the
 * other still needs. After the last pinned relationship ends, both the sample
 * data and the cache entries are gone.
 * ------------------------------------------------------------------------- */
static void test_shared_samples_between_pinned_presets(void)
{
    fluid_settings_t *settings;
    fluid_synth_t *synth;
    int id;

    synth = new_dynamic_synth(&settings, &id);

    /* Nothing is loaded until a preset demands it. */
    assert_cache_consistent_with_residency(synth, id, 0);

    /* Pinning preset 2 loads the four shared square samples exactly once. */
    TEST_SUCCESS(fluid_synth_pin_preset(synth, id, 0, 2));
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 1);
    assert_group_residency(synth, id, SawSamples, N_ELEMENTS(SawSamples), 0);
    assert_cache_consistent_with_residency(synth, id, 4);

    /* Preset 34 shares those samples; its relationship keeps them available
     * without loading a second copy. */
    TEST_SUCCESS(fluid_synth_pin_preset(synth, id, 0, 34));
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 1);
    assert_cache_consistent_with_residency(synth, id, 4);

    /* Releasing one relationship leaves the samples resident for the other. */
    TEST_SUCCESS(fluid_synth_unpin_preset(synth, id, 0, 2));
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 1);
    assert_cache_consistent_with_residency(synth, id, 4);

    /* The last relationship ends: everything is released. */
    TEST_SUCCESS(fluid_synth_unpin_preset(synth, id, 0, 34));
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 0);
    assert_group_residency(synth, id, SawSamples, N_ELEMENTS(SawSamples), 0);
    assert_cache_consistent_with_residency(synth, id, 0);

    /* The same must hold independently of the order the presets are pinned and
     * unpinned in. */
    TEST_SUCCESS(fluid_synth_pin_preset(synth, id, 0, 34));
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 1);
    TEST_SUCCESS(fluid_synth_pin_preset(synth, id, 0, 2));
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 1);
    assert_cache_consistent_with_residency(synth, id, 4);
    TEST_SUCCESS(fluid_synth_unpin_preset(synth, id, 0, 34));
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 1);
    assert_cache_consistent_with_residency(synth, id, 4);
    TEST_SUCCESS(fluid_synth_unpin_preset(synth, id, 0, 2));
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 0);
    assert_cache_consistent_with_residency(synth, id, 0);

    delete_dynamic_synth(synth, settings);
}


/* ---------------------------------------------------------------------------
 * 2. Shared samples are kept resident by every still-valid selected preset.
 *
 * Channel program selection has the same residency semantics as pinning, but
 * the relationship is bound to the channel. Preset 110 shares its square
 * samples with preset 2 and its saw samples with preset 42, so deselecting it
 * must release only what no other selected preset still needs.
 * ------------------------------------------------------------------------- */
static void test_shared_samples_between_selected_presets(void)
{
    fluid_settings_t *settings;
    fluid_synth_t *synth;
    int id;

    synth = new_dynamic_synth(&settings, &id);

    TEST_SUCCESS(fluid_synth_program_select(synth, 0, id, 0, 42));
    assert_group_residency(synth, id, SawSamples, N_ELEMENTS(SawSamples), 1);
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 0);
    assert_cache_consistent_with_residency(synth, id, 4);

    /* Preset 110 adds the square samples and a second relationship on the saw
     * samples that are already resident from preset 42. */
    TEST_SUCCESS(fluid_synth_program_select(synth, 1, id, 0, 110));
    assert_group_residency(synth, id, SawSamples, N_ELEMENTS(SawSamples), 1);
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 1);
    assert_cache_consistent_with_residency(synth, id, 8);

    /* Deselecting 110 releases the square samples but keeps the saw samples,
     * which preset 42 still needs. */
    TEST_SUCCESS(fluid_synth_unset_program(synth, 1));
    assert_group_residency(synth, id, SawSamples, N_ELEMENTS(SawSamples), 1);
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 0);
    assert_cache_consistent_with_residency(synth, id, 4);

    /* The last selected preset goes away. */
    TEST_SUCCESS(fluid_synth_unset_program(synth, 0));
    assert_group_residency(synth, id, SawSamples, N_ELEMENTS(SawSamples), 0);
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 0);
    assert_cache_consistent_with_residency(synth, id, 0);

    delete_dynamic_synth(synth, settings);
}


/* ---------------------------------------------------------------------------
 * 3. A sounding voice keeps its sample data resident across preset
 *    deselect/reselect interleavings, and the data is released once the voice
 *    that owned it has finished.
 *
 * Preset 2 is selected on channel 0 and key 60 starts a note sounding Sq_a1.
 * While that voice plays, the program is unset and the same preset is selected
 * again on another channel. Sq_a1 must never be reloaded or released underneath
 * the voice. The other samples follow their preset relationships. The voice
 * finishes last; then the final relationship ends and everything is released.
 * ------------------------------------------------------------------------- */
static void test_sounding_voice_holds_sample_across_reselection(void)
{
    fluid_settings_t *settings;
    fluid_synth_t *synth;
    int id;
    fluid_sample_t *sq_a1;
    short *original_data;

    synth = new_dynamic_synth(&settings, &id);
    sq_a1 = find_sample(synth, id, "Sq_a1");
    TEST_ASSERT(sq_a1 != NULL);

    TEST_SUCCESS(fluid_synth_program_select(synth, 0, id, 0, 2));
    TEST_SUCCESS(fluid_synth_noteon(synth, 0, 60, 100));
    render(synth, 512);

    assert_voice_owns_sample(single_playing_voice(synth), sq_a1);
    original_data = sq_a1->data;
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 1);
    assert_cache_consistent_with_residency(synth, id, 4);

    /* Deselecting the preset releases the samples that have no sounding voice,
     * while the one the voice owns stays resident. */
    TEST_SUCCESS(fluid_synth_unset_program(synth, 0));
    assert_residency(synth, id, "Sq_a1", 1);
    assert_residency(synth, id, "Sq_a2", 0);
    assert_residency(synth, id, "Sq_a3", 0);
    assert_residency(synth, id, "Sq_a4", 0);
    assert_cache_consistent_with_residency(synth, id, 1);

    /* The retained note keeps the very same sample data (not a reloaded copy)
     * and is still audible. */
    assert_voice_owns_sample(single_playing_voice(synth), sq_a1);
    TEST_ASSERT(sq_a1->data == original_data);
    assert_audible(synth);
    render(synth, 256);
    assert_voice_owns_sample(single_playing_voice(synth), sq_a1);
    TEST_ASSERT(sq_a1->data == original_data);

    /* Selecting the same preset again while the note sounds must reuse the
     * resident data for Sq_a1 instead of loading a second reference. */
    TEST_SUCCESS(fluid_synth_program_select(synth, 1, id, 0, 2));
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 1);
    assert_cache_consistent_with_residency(synth, id, 4);
    assert_voice_owns_sample(single_playing_voice(synth), sq_a1);
    TEST_ASSERT(sq_a1->data == original_data);
    assert_audible(synth);

    /* Deselecting that channel leaves only the voice's own relationship. */
    TEST_SUCCESS(fluid_synth_unset_program(synth, 1));
    assert_residency(synth, id, "Sq_a1", 1);
    assert_residency(synth, id, "Sq_a2", 0);
    assert_residency(synth, id, "Sq_a3", 0);
    assert_residency(synth, id, "Sq_a4", 0);
    assert_cache_consistent_with_residency(synth, id, 1);
    assert_voice_owns_sample(single_playing_voice(synth), sq_a1);
    TEST_ASSERT(sq_a1->data == original_data);

    /* The note ends last: the final relationship disappears and both the
     * sample data and its cache entry are released. */
    TEST_SUCCESS(fluid_synth_noteoff(synth, 0, 60));
    render_until_silent(synth);

    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 0);
    assert_group_residency(synth, id, SawSamples, N_ELEMENTS(SawSamples), 0);
    assert_cache_consistent_with_residency(synth, id, 0);

    delete_dynamic_synth(synth, settings);
    TEST_ASSERT(fluid_samplecache_count_entries() == 0);
}


/* ---------------------------------------------------------------------------
 * 4. Pinning and unpinning a preset that shares the sounding sample must
 *    respect the voice's ownership in both directions.
 *
 * While Sq_a1 sounds, preset 34 (which shares the square samples) is pinned and
 * then unpinned. Pinning must reuse the resident Sq_a1 and only load the
 * samples that are missing; unpinning must not release Sq_a1 while the voice
 * still owns it. The sample is finally released when the voice finishes.
 * ------------------------------------------------------------------------- */
static void test_sounding_voice_survives_pin_unpin_of_sharing_preset(void)
{
    fluid_settings_t *settings;
    fluid_synth_t *synth;
    int id;
    fluid_sample_t *sq_a1;
    short *original_data;

    synth = new_dynamic_synth(&settings, &id);
    sq_a1 = find_sample(synth, id, "Sq_a1");
    TEST_ASSERT(sq_a1 != NULL);

    TEST_SUCCESS(fluid_synth_program_select(synth, 0, id, 0, 2));
    TEST_SUCCESS(fluid_synth_noteon(synth, 0, 60, 100));
    render(synth, 512);
    assert_voice_owns_sample(single_playing_voice(synth), sq_a1);
    original_data = sq_a1->data;
    assert_cache_consistent_with_residency(synth, id, 4);

    /* Drop the channel relationship; only the voice keeps Sq_a1 resident. */
    TEST_SUCCESS(fluid_synth_unset_program(synth, 0));
    assert_residency(synth, id, "Sq_a1", 1);
    assert_residency(synth, id, "Sq_a2", 0);
    assert_residency(synth, id, "Sq_a3", 0);
    assert_residency(synth, id, "Sq_a4", 0);
    assert_cache_consistent_with_residency(synth, id, 1);

    /* Pinning the sharing preset reuses the resident Sq_a1. */
    TEST_SUCCESS(fluid_synth_pin_preset(synth, id, 0, 34));
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 1);
    assert_cache_consistent_with_residency(synth, id, 4);
    assert_voice_owns_sample(single_playing_voice(synth), sq_a1);
    TEST_ASSERT(sq_a1->data == original_data);

    /* Unpinning must not release Sq_a1 while the voice still sounds it. */
    TEST_SUCCESS(fluid_synth_unpin_preset(synth, id, 0, 34));
    assert_residency(synth, id, "Sq_a1", 1);
    assert_residency(synth, id, "Sq_a2", 0);
    assert_residency(synth, id, "Sq_a3", 0);
    assert_residency(synth, id, "Sq_a4", 0);
    assert_cache_consistent_with_residency(synth, id, 1);
    assert_voice_owns_sample(single_playing_voice(synth), sq_a1);
    TEST_ASSERT(sq_a1->data == original_data);
    assert_audible(synth);

    /* The note ends, the last relationship disappears and nothing remains
     * resident or cached. */
    TEST_SUCCESS(fluid_synth_noteoff(synth, 0, 60));
    render_until_silent(synth);

    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 0);
    assert_cache_consistent_with_residency(synth, id, 0);

    delete_dynamic_synth(synth, settings);
    TEST_ASSERT(fluid_samplecache_count_entries() == 0);
}


/* ---------------------------------------------------------------------------
 * 5. The reverse interleaving: the voice finishes while the sharing preset is
 *    still selected, and the preset is released afterwards.
 *
 * Preset 2 sounds on channel 0 and is also selected on channel 1 while the note
 * is held. The note finishes first; the preset relationship on channel 1 keeps
 * the samples resident. Unsetting channel 1 is then the last relationship and
 * must release everything. This catches a stale extra cache reference left
 * behind by the earlier overlapping selection.
 * ------------------------------------------------------------------------- */
static void test_preset_released_after_voice_finished(void)
{
    fluid_settings_t *settings;
    fluid_synth_t *synth;
    int id;
    fluid_sample_t *sq_a1;

    synth = new_dynamic_synth(&settings, &id);
    sq_a1 = find_sample(synth, id, "Sq_a1");
    TEST_ASSERT(sq_a1 != NULL);

    TEST_SUCCESS(fluid_synth_program_select(synth, 0, id, 0, 2));
    TEST_SUCCESS(fluid_synth_noteon(synth, 0, 60, 100));
    render(synth, 512);
    assert_voice_owns_sample(single_playing_voice(synth), sq_a1);

    /* Overlapping selection of the same preset on another channel. */
    TEST_SUCCESS(fluid_synth_program_select(synth, 1, id, 0, 2));
    assert_cache_consistent_with_residency(synth, id, 4);
    assert_voice_owns_sample(single_playing_voice(synth), sq_a1);

    /* The note finishes while the preset is still selected on both channels:
     * the samples stay resident because the preset relationships remain. */
    TEST_SUCCESS(fluid_synth_noteoff(synth, 0, 60));
    render_until_silent(synth);
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 1);
    assert_cache_consistent_with_residency(synth, id, 4);

    /* Releasing one preset relationship still leaves the other. */
    TEST_SUCCESS(fluid_synth_unset_program(synth, 0));
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 1);
    assert_cache_consistent_with_residency(synth, id, 4);

    /* The last relationship is released and everything is dropped. */
    TEST_SUCCESS(fluid_synth_unset_program(synth, 1));
    assert_group_residency(synth, id, SquareSamples, N_ELEMENTS(SquareSamples), 0);
    assert_cache_consistent_with_residency(synth, id, 0);

    delete_dynamic_synth(synth, settings);
    TEST_ASSERT(fluid_samplecache_count_entries() == 0);
}


int main(void)
{
    TEST_DISABLE_STDOUT_BUFFERING();

    test_shared_samples_between_pinned_presets();
    test_shared_samples_between_selected_presets();
    test_sounding_voice_holds_sample_across_reselection();
    test_sounding_voice_survives_pin_unpin_of_sharing_preset();
    test_preset_released_after_voice_finished();

    return EXIT_SUCCESS;
}
