#include "test.h"
#include "fluidsynth.h"
#include "fluid_synth.h"
#include "fluid_voice.h"
#include "fluid_chan.h"
#include "fluid_mod.h"
#include "fluid_gen.h"

#include <cmath>

/*
 * SoundFont layer contract for modulators (SF 2.01 section 9.5.1):
 *
 *  - Instrument zone modulators replace an identical default/instrument
 *    modulator. "Identical" means same destination, sources and source flags;
 *    the amount and the output transform are NOT part of the identity.
 *  - Preset zone modulators are added to an identical modulator that already
 *    exists on the voice, i.e. their amounts accumulate.
 *
 * The expectations below are derived from the numerical relation between the
 * modulation source and the target generator (amount times the mapped source
 * value). The number of modulators in a voice is never used as a proxy for the
 * resulting modulation strength.
 */

namespace
{

constexpr fluid_real_t Tolerance = 1e-4f;

/* Unipolar linear mapping of a 7 bit source (SF 2.01 section 9.5.3). */
fluid_real_t unipolar_linear(int value)
{
    return static_cast<fluid_real_t>(value) / 128.0f;
}

/* Bipolar linear mapping. The full scale value 127 maps to 127/128, not 1.0. */
fluid_real_t bipolar_linear(int value)
{
    return (value == 127) ? 127.0f / 128.0f
           : -1.0f + 2.0f * (static_cast<fluid_real_t>(value) / 128.0f);
}

void expect_close(fluid_real_t actual, fluid_real_t expected, const char *what)
{
    if(std::fabs(actual - expected) > Tolerance)
    {
        fflush(stdout);
        fprintf(stderr, "%s: expected %f, got %f\n", what,
                static_cast<double>(expected), static_cast<double>(actual));
        fflush(stderr);
    }

    TEST_ASSERT(std::fabs(actual - expected) <= Tolerance);
}

void expect_gen_mod(const fluid_voice_t *voice, int gen, fluid_real_t expected,
                    const char *what)
{
    expect_close(voice->gen[gen].mod, expected, what);
}

struct Fixture
{
    fluid_settings_t *settings = nullptr;
    fluid_synth_t *synth = nullptr;
    fluid_sample_t *sample = nullptr;
    short data[256];

    Fixture()
    {
        for(int frame = 0; frame < 256; frame++)
        {
            data[frame] = (frame % 32 < 16) ? 8192 : -8192;
        }

        settings = new_fluid_settings();
        TEST_ASSERT(settings != nullptr);
        TEST_SUCCESS(fluid_settings_setnum(settings, "synth.sample-rate", 44100));
        TEST_SUCCESS(fluid_settings_setint(settings, "synth.reverb.active", 0));
        TEST_SUCCESS(fluid_settings_setint(settings, "synth.chorus.active", 0));

        synth = new_fluid_synth(settings);
        TEST_ASSERT(synth != nullptr);

        sample = new_fluid_sample();
        TEST_ASSERT(sample != nullptr);
        TEST_SUCCESS(fluid_sample_set_sound_data(sample, data, nullptr, 256, 44100, 1));
        TEST_SUCCESS(fluid_sample_set_pitch(sample, 60, 0));
    }

    ~Fixture()
    {
        delete_fluid_synth(synth);
        delete_fluid_sample(sample);
        delete_fluid_settings(settings);
    }

    /* Allocates a voice on channel 0, with the synth's default modulators. */
    fluid_voice_t *alloc_voice(int vel = 100)
    {
        fluid_voice_t *voice = fluid_synth_alloc_voice(synth, sample, 0, 60, vel);
        TEST_ASSERT(voice != nullptr);
        return voice;
    }

    /* Feeds a controller value to the voice exactly like the synth does on a
     * MIDI control change, then recalculates the affected generators. */
    void set_cc_and_modulate(fluid_voice_t *voice, int cc, int value)
    {
        fluid_channel_set_cc(synth->channel[0], cc, value);
        TEST_SUCCESS(fluid_voice_modulate(voice, 1, cc));
    }

    /* Commits queued rvoice updates and runs them, as the render thread does. */
    void dispatch()
    {
        fluid_rvoice_eventhandler_flush(synth->eventhandler);
        fluid_synth_process_event_queue(synth);
    }
};

void make_mod(fluid_mod_t *mod, int src, int flags, int dest, double amount)
{
    FLUID_MEMSET(mod, 0, sizeof(*mod));
    fluid_mod_set_source1(mod, src, flags);
    fluid_mod_set_source2(mod, FLUID_MOD_NONE, 0);
    fluid_mod_set_dest(mod, dest);
    fluid_mod_set_amount(mod, amount);
}

/* Modulator identity must be decided by destination, sources and flags only. */
void test_identity_semantics()
{
    fluid_mod_t base;
    make_mod(&base, MODULATION_MSB,
             FLUID_MOD_CC | FLUID_MOD_LINEAR | FLUID_MOD_UNIPOLAR | FLUID_MOD_POSITIVE,
             GEN_MODLFOTOVOL, 50);
    fluid_mod_set_transform(&base, FLUID_MOD_TRANSFORM_LINEAR);

    TEST_ASSERT(fluid_mod_test_identity(&base, &base));

    /* Amount and transform are not part of the identity. */
    fluid_mod_t mod = base;
    fluid_mod_set_amount(&mod, 250);
    TEST_ASSERT(fluid_mod_test_identity(&base, &mod));

    fluid_mod_set_transform(&mod, FLUID_MOD_TRANSFORM_ABS);
    TEST_ASSERT(fluid_mod_test_identity(&base, &mod));

    /* The destination is part of the identity. */
    mod = base;
    fluid_mod_set_dest(&mod, GEN_MODLFOTOPITCH);
    TEST_ASSERT(!fluid_mod_test_identity(&base, &mod));

    /* The primary source is part of the identity. */
    mod = base;
    fluid_mod_set_source1(&mod, EXPRESSION_MSB,
                          FLUID_MOD_CC | FLUID_MOD_LINEAR | FLUID_MOD_UNIPOLAR | FLUID_MOD_POSITIVE);
    TEST_ASSERT(!fluid_mod_test_identity(&base, &mod));

    /* The primary source flags are part of the identity. */
    mod = base;
    fluid_mod_set_source1(&mod, MODULATION_MSB,
                          FLUID_MOD_CC | FLUID_MOD_CONVEX | FLUID_MOD_UNIPOLAR | FLUID_MOD_POSITIVE);
    TEST_ASSERT(!fluid_mod_test_identity(&base, &mod));

    /* The secondary source is part of the identity. */
    mod = base;
    fluid_mod_set_source2(&mod, FLUID_MOD_VELOCITY, FLUID_MOD_GC);
    TEST_ASSERT(!fluid_mod_test_identity(&base, &mod));

    /* The secondary source flags are part of the identity. */
    mod = base;
    fluid_mod_set_source2(&mod, FLUID_MOD_VELOCITY, FLUID_MOD_GC | FLUID_MOD_BIPOLAR);
    TEST_ASSERT(!fluid_mod_test_identity(&base, &mod));
}

/*
 * An instrument zone modulator replaces the identical default modulator, a
 * preset zone modulator with the same identity accumulates on it, and a preset
 * modulator with a different source contributes its own, independent response.
 */
void test_instrument_overwrites_and_preset_adds()
{
    Fixture fixture;
    fluid_voice_t *voice = fixture.alloc_voice();

    /* Default: CC 10 -> pan, amount 500, bipolar positive linear mapping. */
    static const int cc = PAN_MSB;
    fixture.set_cc_and_modulate(voice, cc, 96);
    expect_gen_mod(voice, GEN_PAN, 500.0f * bipolar_linear(96), "default CC10 -> pan");
    expect_close(voice->pan, 500.0f * bipolar_linear(96), "default pan voice parameter");

    fixture.set_cc_and_modulate(voice, cc, 32);
    expect_gen_mod(voice, GEN_PAN, 500.0f * bipolar_linear(32), "default CC10 -> pan (2)");
    expect_close(voice->pan, 500.0f * bipolar_linear(32), "default pan voice parameter (2)");

    /* Instrument zone: same identity, different amount -> replaces the default. */
    fluid_mod_t instrument_mod;
    make_mod(&instrument_mod, PAN_MSB,
             FLUID_MOD_CC | FLUID_MOD_LINEAR | FLUID_MOD_BIPOLAR | FLUID_MOD_POSITIVE,
             GEN_PAN, 600);
    fluid_voice_add_mod(voice, &instrument_mod, FLUID_VOICE_OVERWRITE);

    fixture.set_cc_and_modulate(voice, cc, 96);
    expect_gen_mod(voice, GEN_PAN, 600.0f * bipolar_linear(96), "instrument CC10 -> pan");
    expect_close(voice->pan, 600.0f * bipolar_linear(96), "instrument pan voice parameter");

    fixture.set_cc_and_modulate(voice, cc, 32);
    expect_gen_mod(voice, GEN_PAN, 600.0f * bipolar_linear(32), "instrument CC10 -> pan (2)");

    /* The bipolar source must stay at 127/128 at full scale, not 1.0. */
    fixture.set_cc_and_modulate(voice, cc, 127);
    expect_gen_mod(voice, GEN_PAN, 600.0f * (127.0f / 128.0f), "instrument CC10 -> pan (full scale)");

    /* Preset zone: identical identity -> amount is added (600 + 200). */
    fluid_mod_t preset_mod;
    make_mod(&preset_mod, PAN_MSB,
             FLUID_MOD_CC | FLUID_MOD_LINEAR | FLUID_MOD_BIPOLAR | FLUID_MOD_POSITIVE,
             GEN_PAN, 200);
    fluid_voice_add_mod(voice, &preset_mod, FLUID_VOICE_ADD);

    fixture.set_cc_and_modulate(voice, cc, 96);
    expect_gen_mod(voice, GEN_PAN, 800.0f * bipolar_linear(96), "preset CC10 -> pan (added)");
    expect_close(voice->pan, 800.0f * bipolar_linear(96), "composed pan voice parameter");

    /* A preset modulator driven by a different controller contributes its own
     * response on the same destination, independently of the CC 10 modulators. */
    fluid_mod_t second_source_mod;
    make_mod(&second_source_mod, MODULATION_MSB,
             FLUID_MOD_CC | FLUID_MOD_LINEAR | FLUID_MOD_UNIPOLAR | FLUID_MOD_POSITIVE,
             GEN_PAN, 100);
    fluid_voice_add_mod(voice, &second_source_mod, FLUID_VOICE_ADD);

    fixture.set_cc_and_modulate(voice, MODULATION_MSB, 64);
    fixture.set_cc_and_modulate(voice, cc, 96);
    expect_gen_mod(voice, GEN_PAN,
                   800.0f * bipolar_linear(96) + 100.0f * unipolar_linear(64),
                   "pan = CC10 response + CC1 response");

    fixture.set_cc_and_modulate(voice, MODULATION_MSB, 127);
    expect_gen_mod(voice, GEN_PAN,
                   800.0f * bipolar_linear(96) + 100.0f * unipolar_linear(127),
                   "pan = CC10 response + CC1 response (full scale)");

    /* Changing CC 1 alone must update the generator as well. */
    fixture.set_cc_and_modulate(voice, MODULATION_MSB, 32);
    expect_gen_mod(voice, GEN_PAN,
                   800.0f * bipolar_linear(96) + 100.0f * unipolar_linear(32),
                   "pan update from CC1 alone");
    expect_close(voice->pan,
                 800.0f * bipolar_linear(96) + 100.0f * unipolar_linear(32),
                 "pan voice parameter from CC1 alone");
}

/*
 * A replacement must take effect in the realtime voice parameters, while a
 * control response that was not replaced keeps its default behaviour.
 */
void test_replacement_preserves_other_controls()
{
    Fixture fixture;
    fluid_voice_t *voice = fixture.alloc_voice();

    /* Defaults: CC 1 -> vibrato LFO pitch depth (amount 50) and
     * CC 91 -> reverb send (amount 200). */
    fixture.set_cc_and_modulate(voice, MODULATION_MSB, 127);
    expect_gen_mod(voice, GEN_VIBLFOTOPITCH, 50.0f * unipolar_linear(127),
                   "default CC1 -> vibrato");

    fixture.set_cc_and_modulate(voice, EFFECTS_DEPTH1, 64);
    expect_gen_mod(voice, GEN_REVERBSEND, 200.0f * unipolar_linear(64),
                   "default CC91 -> reverb");

    fixture.dispatch();
    expect_close(voice->rvoice->envlfo.viblfo_to_pitch, 50.0f * unipolar_linear(127),
                 "default vibrato reaches realtime voice");

    /* Instrument zone: identical identity, amount 100 supersedes the default
     * vibrato relationship. */
    fluid_mod_t instrument_mod;
    make_mod(&instrument_mod, MODULATION_MSB,
             FLUID_MOD_CC | FLUID_MOD_LINEAR | FLUID_MOD_UNIPOLAR | FLUID_MOD_POSITIVE,
             GEN_VIBLFOTOPITCH, 100);
    fluid_voice_add_mod(voice, &instrument_mod, FLUID_VOICE_OVERWRITE);

    fixture.set_cc_and_modulate(voice, MODULATION_MSB, 64);
    expect_gen_mod(voice, GEN_VIBLFOTOPITCH, 100.0f * unipolar_linear(64),
                   "instrument CC1 -> vibrato");

    fixture.dispatch();
    expect_close(voice->rvoice->envlfo.viblfo_to_pitch, 100.0f * unipolar_linear(64),
                 "instrument vibrato reaches realtime voice");

    fixture.set_cc_and_modulate(voice, MODULATION_MSB, 127);
    expect_gen_mod(voice, GEN_VIBLFOTOPITCH, 100.0f * unipolar_linear(127),
                   "instrument CC1 -> vibrato (full scale)");
    fixture.dispatch();
    expect_close(voice->rvoice->envlfo.viblfo_to_pitch, 100.0f * unipolar_linear(127),
                 "instrument vibrato reaches realtime voice (full scale)");

    /* The reverb send was not replaced and must keep its default response. */
    fixture.set_cc_and_modulate(voice, EFFECTS_DEPTH1, 64);
    expect_gen_mod(voice, GEN_REVERBSEND, 200.0f * unipolar_linear(64),
                   "unreplaced CC91 -> reverb");

    fixture.set_cc_and_modulate(voice, EFFECTS_DEPTH1, 127);
    expect_gen_mod(voice, GEN_REVERBSEND, 200.0f * unipolar_linear(127),
                   "unreplaced CC91 -> reverb (full scale)");
    expect_close(voice->reverb_send, 200.0f * unipolar_linear(127) / 1000.0f,
                 "reverb send voice parameter");

    fixture.set_cc_and_modulate(voice, EFFECTS_DEPTH1, 32);
    expect_gen_mod(voice, GEN_REVERBSEND, 200.0f * unipolar_linear(32),
                   "unreplaced CC91 -> reverb (low value)");
    expect_close(voice->reverb_send, 200.0f * unipolar_linear(32) / 1000.0f,
                 "reverb send voice parameter (low value)");
}

/*
 * A default modulator registered through the public API composes with
 * soundfont modulators the same way built-in defaults do.
 */
void test_default_api_modulator_composition()
{
    Fixture fixture;

    fluid_mod_t default_mod;
    make_mod(&default_mod, EFFECTS_DEPTH2,
             FLUID_MOD_CC | FLUID_MOD_LINEAR | FLUID_MOD_UNIPOLAR | FLUID_MOD_POSITIVE,
             GEN_MODLFOTOVOL, 24);
    TEST_SUCCESS(fluid_synth_add_default_mod(fixture.synth, &default_mod, FLUID_SYNTH_ADD));

    fluid_voice_t *voice = fixture.alloc_voice();

    fixture.set_cc_and_modulate(voice, EFFECTS_DEPTH2, 64);
    expect_gen_mod(voice, GEN_MODLFOTOVOL, 24.0f * unipolar_linear(64),
                   "API default CC92 -> modLFO volume");
    fixture.dispatch();
    expect_close(voice->rvoice->envlfo.modlfo_to_vol, 24.0f * unipolar_linear(64),
                 "API default modLFO volume reaches realtime voice");

    /* Instrument zone supersedes the default amount. */
    fluid_mod_t instrument_mod;
    make_mod(&instrument_mod, EFFECTS_DEPTH2,
             FLUID_MOD_CC | FLUID_MOD_LINEAR | FLUID_MOD_UNIPOLAR | FLUID_MOD_POSITIVE,
             GEN_MODLFOTOVOL, 48);
    fluid_voice_add_mod(voice, &instrument_mod, FLUID_VOICE_OVERWRITE);

    fixture.set_cc_and_modulate(voice, EFFECTS_DEPTH2, 96);
    expect_gen_mod(voice, GEN_MODLFOTOVOL, 48.0f * unipolar_linear(96),
                   "instrument CC92 -> modLFO volume");
    fixture.dispatch();
    expect_close(voice->rvoice->envlfo.modlfo_to_vol, 48.0f * unipolar_linear(96),
                 "instrument modLFO volume reaches realtime voice");

    /* Preset zone adds to the instrument amount (48 + 12). */
    fluid_mod_t preset_mod;
    make_mod(&preset_mod, EFFECTS_DEPTH2,
             FLUID_MOD_CC | FLUID_MOD_LINEAR | FLUID_MOD_UNIPOLAR | FLUID_MOD_POSITIVE,
             GEN_MODLFOTOVOL, 12);
    fluid_voice_add_mod(voice, &preset_mod, FLUID_VOICE_ADD);

    fixture.set_cc_and_modulate(voice, EFFECTS_DEPTH2, 32);
    expect_gen_mod(voice, GEN_MODLFOTOVOL, 60.0f * unipolar_linear(32),
                   "preset CC92 -> modLFO volume (added)");
    fixture.dispatch();
    expect_close(voice->rvoice->envlfo.modlfo_to_vol, 60.0f * unipolar_linear(32),
                 "composed modLFO volume reaches realtime voice");
}

/*
 * Velocity -> attenuation: replacing the default relationship with half the
 * amount must halve the velocity-dependent attenuation increment, whatever the
 * concave mapping does at each velocity. The realtime attenuation must reflect
 * the composed generator value.
 */
void test_velocity_attenuation_replacement()
{
    Fixture fixture;

    fluid_voice_t *default_voice = fixture.alloc_voice();
    static const int vel_a = 100;
    static const int vel_b = 40;

    default_voice->vel = vel_a;
    TEST_SUCCESS(fluid_voice_modulate(default_voice, 0, FLUID_MOD_VELOCITY));
    const fluid_real_t default_a = default_voice->gen[GEN_ATTENUATION].mod;

    default_voice->vel = vel_b;
    TEST_SUCCESS(fluid_voice_modulate(default_voice, 0, FLUID_MOD_VELOCITY));
    const fluid_real_t default_b = default_voice->gen[GEN_ATTENUATION].mod;

    /* The default velocity relationship must actually depend on velocity. */
    TEST_ASSERT(std::fabs(default_a - default_b) > 1.0f);

    /* Same identity as the default velocity -> attenuation modulator, only the
     * amount is halved. */
    fluid_voice_t *replaced_voice = fixture.alloc_voice();
    fluid_mod_t half_velocity_mod;
    make_mod(&half_velocity_mod, FLUID_MOD_VELOCITY,
             FLUID_MOD_GC | FLUID_MOD_CONCAVE | FLUID_MOD_UNIPOLAR | FLUID_MOD_NEGATIVE,
             GEN_ATTENUATION, FLUID_PEAK_ATTENUATION / 2.0);
    fluid_voice_add_mod(replaced_voice, &half_velocity_mod, FLUID_VOICE_OVERWRITE);

    replaced_voice->vel = vel_a;
    TEST_SUCCESS(fluid_voice_modulate(replaced_voice, 0, FLUID_MOD_VELOCITY));
    const fluid_real_t replaced_a = replaced_voice->gen[GEN_ATTENUATION].mod;

    replaced_voice->vel = vel_b;
    TEST_SUCCESS(fluid_voice_modulate(replaced_voice, 0, FLUID_MOD_VELOCITY));
    const fluid_real_t replaced_b = replaced_voice->gen[GEN_ATTENUATION].mod;

    /* Halving the amount halves the slope of the velocity -> attenuation
     * relation, independent of the mapping curve. */
    expect_close(replaced_a - replaced_b, (default_a - default_b) / 2.0f,
                 "halved velocity -> attenuation slope");

    /* The realtime attenuation follows the replaced generator relationship. */
    fixture.dispatch();
    expect_close(replaced_voice->attenuation, replaced_voice->gen[GEN_ATTENUATION].mod,
                 "replaced attenuation voice parameter");
    expect_close(replaced_voice->rvoice->dsp.attenuation, replaced_voice->attenuation,
                 "replaced attenuation reaches realtime voice");
}

} // namespace

int main(void)
{
    TEST_DISABLE_STDOUT_BUFFERING();

    test_identity_semantics();
    test_instrument_overwrites_and_preset_adds();
    test_replacement_preserves_other_controls();
    test_default_api_modulator_composition();
    test_velocity_attenuation_replacement();

    return EXIT_SUCCESS;
}
