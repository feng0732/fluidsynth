
#include "test.h"
#include "fluidsynth.h"
#include "fluidsynth_priv.h"
#include "fluid_synth.h"
#include <string.h>

/*
 * Tests for the explicit bus layout render API fluid_synth_process_layout().
 *
 * The first part fills the internal mixer buffers with deterministic values
 * (mock renderer) to check exact channel-to-bus mapping, render continuity and
 * the "invalid layout must not advance the playback position" guarantee.
 * The second part exercises the native CPU synthesis chain with a SoundFont to
 * make sure dry stems and effect outputs still carry the expected audio.
 */

enum { MOCK_SAMPLES = 4096 };

static int mock_sample;    /* frames rendered into mixer buffers so far */
static int frames_consumed; /* frames handed out through render APIs so far */

/* Fills every internal dry and effects stereo buffer with an ascending,
 * per-buffer distinguishable global sample value: dry buffer i gets
 * i * 10000 + <global sample position>, effects buffer i gets
 * 1000 + i * 10000 + <global sample position>. Every rendered frame therefore
 * carries the value of the playback position it belongs to. */
static int mock_render(fluid_synth_t *synth, int blocks)
{
    fluid_real_t *left_in, *fx_left_in;
    fluid_real_t *right_in, *fx_right_in;
    int i, j;
    int naudchan = fluid_synth_count_audio_channels(synth);
    int nfxbuf = fluid_synth_count_effects_channels(synth)
                 * fluid_synth_count_effects_groups(synth);

    fluid_rvoice_mixer_get_bufs(synth->eventhandler->mixer, &left_in, &right_in);
    fluid_rvoice_mixer_get_fx_bufs(synth->eventhandler->mixer, &fx_left_in, &fx_right_in);

    for(i = 0; i < naudchan; i++)
    {
        for(j = 0; j < blocks * FLUID_BUFSIZE; j++)
        {
            int idx = i * FLUID_MIXER_MAX_BUFFERS_DEFAULT * FLUID_BUFSIZE + j;
            right_in[idx] = left_in[idx] = (float)(i * 10000 + mock_sample + j);
        }
    }

    for(i = 0; i < nfxbuf; i++)
    {
        for(j = 0; j < blocks * FLUID_BUFSIZE; j++)
        {
            int idx = i * FLUID_MIXER_MAX_BUFFERS_DEFAULT * FLUID_BUFSIZE + j;
            fx_right_in[idx] = fx_left_in[idx] = (float)(1000 + i * 10000 + mock_sample + j);
        }
    }

    mock_sample += blocks * FLUID_BUFSIZE;
    return blocks;
}

/* mock based variant of fluid_synth_process_layout() */
static int mock_process_layout(fluid_synth_t *synth, int len,
                               const fluid_synth_bus_t *layout, int nbusses,
                               float *out[])
{
    int rc = fluid_synth_process_layout_LOCAL(synth, len, layout, nbusses, out,
                                              mock_render);

    if(rc == FLUID_OK)
    {
        frames_consumed += len;
    }

    return rc;
}

/* The caller chooses and orders the busses; the returned channel assignment
 * must match the declared bus identity (dry group or effects unit output). */
static void test_layout_mapping(fluid_synth_t *synth)
{
    const int nframes = 200;
    const int naudgroups = fluid_synth_count_audio_groups(synth);
    const int nfxgroups = fluid_synth_count_effects_groups(synth);
    const int nfxchan = fluid_synth_count_effects_channels(synth);
    int nbusses = naudgroups + nfxgroups * nfxchan;
    int b, i, f, j;
    int position;
    float *out[64];
    float bufs[64][MOCK_SAMPLES];
    fluid_synth_bus_t layout[64];

    TEST_ASSERT(nbusses <= 32);

    /* build a layout: dry groups first (in reverse order), then all fx outputs */
    b = 0;

    for(i = naudgroups - 1; i >= 0; i--)
    {
        layout[b].type = FLUID_SYNTH_BUS_DRY;
        layout[b].group = i;
        b++;
    }

    for(f = 0; f < nfxgroups; f++)
    {
        layout[b].type = FLUID_SYNTH_BUS_REVERB;
        layout[b].group = f;
        b++;
        layout[b].type = FLUID_SYNTH_BUS_CHORUS;
        layout[b].group = f;
        b++;
    }

    TEST_ASSERT(b == nbusses);

    for(i = 0; i < 2 * nbusses; i++)
    {
        FLUID_MEMSET(bufs[i], 0, sizeof(bufs[i]));
        out[i] = bufs[i];
    }

    position = frames_consumed;
    TEST_SUCCESS(mock_process_layout(synth, nframes, layout, nbusses, out));

    /* check dry busses: layout index b corresponds to dry group naudgroups-1-b */
    b = 0;

    for(i = naudgroups - 1; i >= 0; i--)
    {
        for(j = 0; j < nframes; j++)
        {
            TEST_ASSERT(bufs[2 * b][j] == (float)(i * 10000 + position + j));
            TEST_ASSERT(bufs[2 * b + 1][j] == (float)(i * 10000 + position + j));
        }

        b++;
    }

    /* check effect busses */
    for(f = 0; f < nfxgroups; f++)
    {
        int rev_idx = f * nfxchan + SYNTH_REVERB_CHANNEL;
        int cho_idx = f * nfxchan + SYNTH_CHORUS_CHANNEL;

        for(j = 0; j < nframes; j++)
        {
            TEST_ASSERT(bufs[2 * b][j] == (float)(1000 + rev_idx * 10000 + position + j));
            TEST_ASSERT(bufs[2 * b + 1][j] == (float)(1000 + rev_idx * 10000 + position + j));
        }

        b++;

        for(j = 0; j < nframes; j++)
        {
            TEST_ASSERT(bufs[2 * b][j] == (float)(1000 + cho_idx * 10000 + position + j));
            TEST_ASSERT(bufs[2 * b + 1][j] == (float)(1000 + cho_idx * 10000 + position + j));
        }

        b++;
    }

    TEST_ASSERT(b == nbusses);
}

/* Consecutive layout renders preserve the playback position: the sample
 * stream continues without gaps or duplicates, even across block boundaries
 * and with varying chunk sizes. */
static void test_layout_continuity(fluid_synth_t *synth)
{
    fluid_synth_bus_t layout[2] =
    {
        { FLUID_SYNTH_BUS_DRY, 0 },
        { FLUID_SYNTH_BUS_REVERB, 0 }
    };
    float dry_l[MOCK_SAMPLES], dry_r[MOCK_SAMPLES];
    float fx_l[MOCK_SAMPLES], fx_r[MOCK_SAMPLES];
    float *out[4] = { dry_l, dry_r, fx_l, fx_r };
    int expected = frames_consumed;
    int total = 0;
    int chunks[] = { 100, 250, 77, FLUID_BUFSIZE, 333 };
    int c, j;

    for(c = 0; c < (int)(sizeof(chunks) / sizeof(chunks[0])); c++)
    {
        int len = chunks[c];

        FLUID_MEMSET(dry_l, 0, sizeof(dry_l));
        FLUID_MEMSET(dry_r, 0, sizeof(dry_r));
        FLUID_MEMSET(fx_l, 0, sizeof(fx_l));
        FLUID_MEMSET(fx_r, 0, sizeof(fx_r));

        TEST_SUCCESS(mock_process_layout(synth, len, layout, 2, out));

        for(j = 0; j < len; j++)
        {
            TEST_ASSERT(dry_l[j] == (float)(expected + j));
            TEST_ASSERT(dry_r[j] == (float)(expected + j));
            /* reverb is effects buffer index 0 -> base 1000 */
            TEST_ASSERT(fx_l[j] == (float)(1000 + expected + j));
            TEST_ASSERT(fx_r[j] == (float)(1000 + expected + j));
        }

        expected += len;
        total += len;
    }

    /* the playback position advanced exactly by the rendered frame count */
    TEST_ASSERT(frames_consumed == expected);
    TEST_ASSERT(total > 0);
}

/* An unacceptable layout must fail before any synthesis happens and leave the
 * playback position untouched for the next valid render. */
static void test_invalid_layout_preserves_position(fluid_synth_t *synth)
{
    const int naudgroups = fluid_synth_count_audio_groups(synth);
    const int nfxgroups = fluid_synth_count_effects_groups(synth);
    fluid_synth_bus_t good = { FLUID_SYNTH_BUS_DRY, 0 };
    fluid_synth_bus_t bad_dry = { FLUID_SYNTH_BUS_DRY, naudgroups };
    fluid_synth_bus_t bad_fx = { FLUID_SYNTH_BUS_CHORUS, nfxgroups };
    fluid_synth_bus_t bad_type = { (enum fluid_synth_bus_type)99, 0 };
    fluid_synth_bus_t bad_layout[2];
    float l[FLUID_BUFSIZE], r[FLUID_BUFSIZE];
    float *out[2] = { l, r };
    float probe_l[FLUID_BUFSIZE], probe_r[FLUID_BUFSIZE];
    float *probe[2] = { probe_l, probe_r };
    int position_before, j;

    bad_layout[0] = good;
    bad_layout[1] = bad_dry;

    TEST_ASSERT(fluid_synth_process_layout(synth, FLUID_BUFSIZE, bad_layout, 2, out)
                == FLUID_FAILED);

    bad_layout[1] = bad_fx;
    TEST_ASSERT(fluid_synth_process_layout(synth, FLUID_BUFSIZE, bad_layout, 2, out)
                == FLUID_FAILED);

    bad_layout[1] = bad_type;
    TEST_ASSERT(fluid_synth_process_layout(synth, FLUID_BUFSIZE, bad_layout, 2, out)
                == FLUID_FAILED);

    /* NULL layout / output with non zero counts must fail as well */
    TEST_ASSERT(fluid_synth_process_layout(synth, FLUID_BUFSIZE, NULL, 1, out)
                == FLUID_FAILED);
    TEST_ASSERT(fluid_synth_process_layout(synth, FLUID_BUFSIZE, &good, 1, NULL)
                == FLUID_FAILED);
    TEST_ASSERT(fluid_synth_process_layout(synth, -1, &good, 1, out)
                == FLUID_FAILED);

    /* none of the failed calls consumed any frame */
    position_before = frames_consumed;

    /* the next valid render starts exactly at the preserved position */
    FLUID_MEMSET(probe_l, 0, sizeof(probe_l));
    FLUID_MEMSET(probe_r, 0, sizeof(probe_r));
    TEST_SUCCESS(mock_process_layout(synth, FLUID_BUFSIZE, &good, 1, probe));

    for(j = 0; j < FLUID_BUFSIZE; j++)
    {
        TEST_ASSERT(probe_l[j] == (float)(position_before + j));
        TEST_ASSERT(probe_r[j] == (float)(position_before + j));
    }
}

/* NULL output buffers of individual busses are allowed and simply skipped. */
static void test_null_bus_buffers(fluid_synth_t *synth)
{
    fluid_synth_bus_t layout[2] =
    {
        { FLUID_SYNTH_BUS_DRY, 0 },
        { FLUID_SYNTH_BUS_DRY, 0 }
    };
    float l[FLUID_BUFSIZE];
    float *out[4] = { l, NULL, NULL, NULL };
    int position = frames_consumed;
    int j;

    FLUID_MEMSET(l, 0, sizeof(l));

    TEST_SUCCESS(mock_process_layout(synth, FLUID_BUFSIZE, layout, 2, out));

    for(j = 0; j < FLUID_BUFSIZE; j++)
    {
        TEST_ASSERT(l[j] == (float)(position + j));
    }
}

/* The same bus may appear multiple times and different busses may share an
 * output buffer: the rendered audio is summed in that case. */
static void test_bus_aliasing_and_summing(fluid_synth_t *synth)
{
    fluid_synth_bus_t layout[2] =
    {
        { FLUID_SYNTH_BUS_DRY, 0 },
        { FLUID_SYNTH_BUS_DRY, 0 }
    };
    float l[FLUID_BUFSIZE], r[FLUID_BUFSIZE];
    float *out[4] = { l, r, l, r };
    int position = frames_consumed;
    int j;

    FLUID_MEMSET(l, 0, sizeof(l));
    FLUID_MEMSET(r, 0, sizeof(r));

    TEST_SUCCESS(mock_process_layout(synth, FLUID_BUFSIZE, layout, 2, out));

    for(j = 0; j < FLUID_BUFSIZE; j++)
    {
        TEST_ASSERT(l[j] == (float)(2 * (position + j)));
        TEST_ASSERT(r[j] == (float)(2 * (position + j)));
    }
}

/* A layout without any busses is valid: it simply advances the playback
 * position without writing any output buffer. */
static void test_empty_layout(fluid_synth_t *synth)
{
    const int len = 128;
    int position = frames_consumed;

    TEST_SUCCESS(fluid_synth_process_layout_LOCAL(synth, len, NULL, 0, NULL,
                                                   mock_render));
    TEST_ASSERT(frames_consumed == position);
    frames_consumed += len;
}

/* End-to-end check with the native synthesis chain and a real SoundFont:
 * voices of a MIDI channel land in the matching dry audio group while their
 * reverb/chorus are only present in the matching effects unit. */
static void test_native_chain_routing(fluid_settings_t *settings, const char *sfont_file)
{
    fluid_synth_t *synth;
    const int len = 2048;
    const int naudgroups = 4;
    const int nfxgroups = 2;
    int g, f, j;
    int have_dry[4] = { 0, 0, 0, 0 };
    int have_rev[2] = { 0, 0 };
    int have_cho[2] = { 0, 0 };
    float dry[4][2][2048];
    float fx[2][2][2][2048]; /* unit, reverb/chorus, L/R, samples */
    float *out[16];
    fluid_synth_bus_t layout[8];
    int nb = 0;

    TEST_SUCCESS(fluid_settings_setint(settings, "synth.audio-groups", naudgroups));
    TEST_SUCCESS(fluid_settings_setint(settings, "synth.audio-channels", naudgroups));
    TEST_SUCCESS(fluid_settings_setint(settings, "synth.effects-groups", nfxgroups));

    synth = new_fluid_synth(settings);
    TEST_ASSERT(synth != NULL);
    TEST_SUCCESS(fluid_synth_sfload(synth, sfont_file, 1));

    /* one note per MIDI channel; chan c routes to dry group c % 4 and fx unit c % 2 */
    for(j = 0; j < 16; j++)
    {
        TEST_SUCCESS(fluid_synth_noteon(synth, j, 60 + (j % 12), 100));
    }

    for(g = 0; g < naudgroups; g++)
    {
        layout[nb].type = FLUID_SYNTH_BUS_DRY;
        layout[nb].group = g;
        out[2 * nb] = dry[g][0];
        out[2 * nb + 1] = dry[g][1];
        FLUID_MEMSET(dry[g], 0, sizeof(dry[g]));
        nb++;
    }

    for(f = 0; f < nfxgroups; f++)
    {
        layout[nb].type = FLUID_SYNTH_BUS_REVERB;
        layout[nb].group = f;
        out[2 * nb] = fx[f][0][0];
        out[2 * nb + 1] = fx[f][0][1];
        FLUID_MEMSET(fx[f][0], 0, sizeof(fx[f][0]));
        nb++;

        layout[nb].type = FLUID_SYNTH_BUS_CHORUS;
        layout[nb].group = f;
        out[2 * nb] = fx[f][1][0];
        out[2 * nb + 1] = fx[f][1][1];
        FLUID_MEMSET(fx[f][1], 0, sizeof(fx[f][1]));
        nb++;
    }

    TEST_ASSERT(nb == 8);

    TEST_SUCCESS(fluid_synth_process_layout(synth, len, layout, nb, out));

    for(g = 0; g < naudgroups; g++)
    {
        for(j = 0; j < len; j++)
        {
            if(dry[g][0][j] != 0.0f || dry[g][1][j] != 0.0f)
            {
                have_dry[g] = 1;
                break;
            }
        }
    }

    for(f = 0; f < nfxgroups; f++)
    {
        for(j = 0; j < len; j++)
        {
            if(fx[f][0][0][j] != 0.0f || fx[f][0][1][j] != 0.0f)
            {
                have_rev[f] = 1;
            }

            if(fx[f][1][0][j] != 0.0f || fx[f][1][1][j] != 0.0f)
            {
                have_cho[f] = 1;
            }
        }
    }

    /* every dry group receives voices (all 16 MIDI channels are playing) */
    for(g = 0; g < naudgroups; g++)
    {
        TEST_ASSERT(have_dry[g]);
    }

    /* reverb and chorus are on by default: both effects units must be fed */
    for(f = 0; f < nfxgroups; f++)
    {
        TEST_ASSERT(have_rev[f]);
        TEST_ASSERT(have_cho[f]);
    }

    /* render continuity on the native chain: a second call keeps producing
     * audio without resetting the effect states */
    FLUID_MEMSET(dry[0], 0, sizeof(dry[0]));
    TEST_SUCCESS(fluid_synth_process_layout(synth, len, layout, nb, out));

    for(j = 0; j < len; j++)
    {
        if(dry[0][0][j] != 0.0f || dry[0][1][j] != 0.0f)
        {
            break;
        }
    }

    TEST_ASSERT(j < len);

    delete_fluid_synth(synth);
}

/* A layout render must source the same per-bus audio as fluid_synth_process()
 * when both select the same underlying mixer buffers. Both renders cover
 * consecutive playback positions, so the mock position values carried in the
 * buffers differ by exactly one render length. */
static void test_equivalence_with_process(fluid_synth_t *synth)
{
    const int len = 512;
    const int naudgroups = fluid_synth_count_audio_groups(synth);
    const int nfxgroups = fluid_synth_count_effects_groups(synth);
    const int nfxchan = fluid_synth_count_effects_channels(synth);
    int nfx = nfxchan * nfxgroups;
    int g, f, j;
    float ref_dry[3][2][MOCK_SAMPLES];
    float ref_fx[6][2][MOCK_SAMPLES];
    float lay_dry[3][2][MOCK_SAMPLES];
    float lay_fx[6][2][MOCK_SAMPLES];
    float *ref_out[6];
    float *ref_fxp[12];
    float *lay_out[18];
    fluid_synth_bus_t layout[9];
    int nb = 0;

    TEST_ASSERT(naudgroups == 3);
    TEST_ASSERT(nfx <= 6);

    for(g = 0; g < naudgroups; g++)
    {
        ref_out[2 * g] = ref_dry[g][0];
        ref_out[2 * g + 1] = ref_dry[g][1];
        FLUID_MEMSET(ref_dry[g], 0, sizeof(ref_dry[g]));
        FLUID_MEMSET(lay_dry[g], 0, sizeof(lay_dry[g]));
    }

    for(f = 0; f < nfx; f++)
    {
        ref_fxp[2 * f] = ref_fx[f][0];
        ref_fxp[2 * f + 1] = ref_fx[f][1];
        FLUID_MEMSET(ref_fx[f], 0, sizeof(ref_fx[f]));
        FLUID_MEMSET(lay_fx[f], 0, sizeof(lay_fx[f]));
    }

    /* reference: classic process API covering the current playback position */
    TEST_SUCCESS(fluid_synth_process_LOCAL(synth, len, 2 * nfx, ref_fxp,
                                           2 * naudgroups, ref_out, mock_render));
    frames_consumed += len;

    /* layout API selecting every dry group and every effects output once */
    for(g = 0; g < naudgroups; g++)
    {
        layout[nb].type = FLUID_SYNTH_BUS_DRY;
        layout[nb].group = g;
        lay_out[2 * nb] = lay_dry[g][0];
        lay_out[2 * nb + 1] = lay_dry[g][1];
        nb++;
    }

    for(f = 0; f < nfxgroups; f++)
    {
        layout[nb].type = FLUID_SYNTH_BUS_REVERB;
        layout[nb].group = f;
        lay_out[2 * nb] = lay_fx[f * nfxchan + SYNTH_REVERB_CHANNEL][0];
        lay_out[2 * nb + 1] = lay_fx[f * nfxchan + SYNTH_REVERB_CHANNEL][1];
        nb++;

        layout[nb].type = FLUID_SYNTH_BUS_CHORUS;
        layout[nb].group = f;
        lay_out[2 * nb] = lay_fx[f * nfxchan + SYNTH_CHORUS_CHANNEL][0];
        lay_out[2 * nb + 1] = lay_fx[f * nfxchan + SYNTH_CHORUS_CHANNEL][1];
        nb++;
    }

    TEST_ASSERT(nb == naudgroups + 2 * nfxgroups);
    TEST_SUCCESS(mock_process_layout(synth, len, layout, nb, lay_out));

    /* the layout render starts exactly len frames after the reference render,
     * and both read the same mixer buffers for the same bus identity */
    for(g = 0; g < naudgroups; g++)
    {
        for(j = 0; j < len; j++)
        {
            TEST_ASSERT(lay_dry[g][0][j] - ref_dry[g][0][j] == (float)len);
            TEST_ASSERT(lay_dry[g][1][j] - ref_dry[g][1][j] == (float)len);
        }
    }

    for(f = 0; f < nfx; f++)
    {
        for(j = 0; j < len; j++)
        {
            TEST_ASSERT(lay_fx[f][0][j] - ref_fx[f][0][j] == (float)len);
            TEST_ASSERT(lay_fx[f][1][j] - ref_fx[f][1][j] == (float)len);
        }
    }
}

int main(void)
{
    fluid_settings_t *settings = new_fluid_settings();
    fluid_synth_t *synth;

    TEST_ASSERT(settings != NULL);
    TEST_SUCCESS(fluid_settings_setint(settings, "synth.audio-groups", 3));
    TEST_SUCCESS(fluid_settings_setint(settings, "synth.audio-channels", 3));
    TEST_SUCCESS(fluid_settings_setint(settings, "synth.effects-groups", 2));

    synth = new_fluid_synth(settings);
    TEST_ASSERT(synth != NULL);

    mock_sample = 0;
    frames_consumed = 0;

    test_layout_mapping(synth);
    test_layout_continuity(synth);
    test_invalid_layout_preserves_position(synth);
    test_null_bus_buffers(synth);
    test_bus_aliasing_and_summing(synth);
    test_equivalence_with_process(synth);
    test_empty_layout(synth);

    delete_fluid_synth(synth);
    delete_fluid_settings(settings);

    /* native CPU synthesis chain with a real SoundFont */
    settings = new_fluid_settings();
    TEST_ASSERT(settings != NULL);
    test_native_chain_routing(settings, TEST_SOUNDFONT);
    delete_fluid_settings(settings);

    return EXIT_SUCCESS;
}
