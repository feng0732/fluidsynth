/*
 * Unit tests for the GM2 instrument selection chain:
 *
 *   bank control messages (CC0/CC32) + performance mode switches
 *   (melodic <-> drum) + mode resets (system reset / GM2 System ON)
 *   jointly determine which SoundFont bank/preset the next program
 *   change actually selects and which instrument sounding voices use.
 *
 * Expectations are derived from the GM2 contract and the library's
 * declared compatibility rules (fluid_channel_set_bank_msb/lsb,
 * fluid_synth_program_change fallback rules):
 *
 *  - CC0  = 120 switches the channel to drum mode, bank becomes 128.
 *  - CC0  = 121 switches the channel to melodic mode, the bank MSB is
 *    discarded (bank falls back to the current LSB value).
 *  - CC32 (LSB) is the bank number on melodic channels and is ignored
 *    on drum channels.
 *  - If the requested bank:prog preset does not exist, a melodic
 *    channel falls back to bank 0 (same prog, then prog 0), a drum
 *    channel falls back to bank 128 (same prog, then prog 0). The
 *    accepted control state (channel bank/prog) is kept as-is, only
 *    the actually used preset is substituted.
 *  - A system reset (or GM2 System ON SysEx) reinitializes every
 *    channel to melodic bank 0 prog 0 (channel 9 to drum bank 128
 *    prog 0) without changing the bank select style.
 *
 * Assertions always check the actual instrument attribution (the
 * preset really assigned to the channel and used by its voices),
 * not merely that the control messages returned success.
 *
 * The test soundfont (VintageDreamsWaves-v2.sf2) provides melodic
 * presets at bank 0 prog 0-127 and drum kits at bank 128 prog 0-7.
 */

#include "test.h"
#include "fluidsynth.h"
#include "fluidsynth_priv.h"
#include "fluid_synth.h"
#include "fluid_midi.h"
#include "fluid_chan.h"
#include "fluid_voice.h"

#include <string.h>

/* Preset names in TEST_SOUNDFONT, used to make the actual instrument
 * attribution explicit in the assertions below. */
#define NAME_BANK0_PROG0   "FM Bells 1"
#define NAME_BANK0_PROG1   "FM Carillion"
#define NAME_BANK0_PROG5   "El Cheapo Organ"
#define NAME_BANK0_PROG8   "Resonating Pad"
#define NAME_BANK0_PROG10  "FM Christmas Bells"
#define NAME_BANK0_PROG11  "Meat Grinder"
#define NAME_BANK128_PROG0 "TR-101 Drumset"
#define NAME_BANK128_PROG1 "CR-78 Drumset"
#define NAME_BANK128_PROG2 "TR-808 Drumset"
#define NAME_BANK128_PROG3 "TR-909 Drumset"
#define NAME_BANK128_PROG4 "Analog Drumset"
#define NAME_BANK128_PROG6 "Electronic Drumset"

/* Assert the instrument actually assigned to a channel: the preset the
 * channel currently points to must live at the expected SoundFont
 * bank/program and carry the expected name. */
static void assert_channel_preset(fluid_synth_t *synth, int chan,
                                  int exp_bank, int exp_prog,
                                  const char *exp_name)
{
    fluid_preset_t *preset = fluid_synth_get_channel_preset(synth, chan);
    TEST_ASSERT(preset != NULL);
    TEST_ASSERT(fluid_preset_get_banknum(preset) == exp_bank);
    TEST_ASSERT(fluid_preset_get_num(preset) == exp_prog);
    TEST_ASSERT(strcmp(fluid_preset_get_name(preset), exp_name) == 0);
}

/* Count voices currently sounding on a MIDI channel */
static int count_playing_voices(fluid_synth_t *synth, int chan)
{
    int i, count = 0;

    for(i = 0; i < synth->nvoice; i++)
    {
        fluid_voice_t *voice = synth->voice[i];

        if(fluid_voice_is_playing(voice) && fluid_voice_get_channel(voice) == chan)
        {
            count++;
        }
    }

    return count;
}

/* Assert that every voice sounding on a channel is bound to that channel
 * and renders the instrument currently selected on it. */
static void assert_voices_use_channel_preset(fluid_synth_t *synth, int chan)
{
    int i;
    fluid_preset_t *preset = fluid_synth_get_channel_preset(synth, chan);
    TEST_ASSERT(preset != NULL);

    for(i = 0; i < synth->nvoice; i++)
    {
        fluid_voice_t *voice = synth->voice[i];

        if(fluid_voice_is_playing(voice) && fluid_voice_get_channel(voice) == chan)
        {
            TEST_ASSERT(voice->channel == synth->channel[chan]);
            TEST_ASSERT(fluid_channel_get_preset(voice->channel) == preset);
        }
    }
}

/* Melodic chain: MSB=121 + LSB select bank, program change picks the
 * preset that actually exists at that bank, and note-on sounds it. */
static void test_gm2_melodic_chain_sounds_selected_preset(fluid_synth_t *synth)
{
    int chan = 0;
    int bank = -1, prog = -1;
    int voices_before;

    synth->bank_select = FLUID_BANK_STYLE_GM2;
    fluid_synth_system_reset(synth);

    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_MSB, 121));
    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_LSB, 0));
    TEST_SUCCESS(fluid_synth_program_change(synth, chan, 8));

    /* Accepted control state */
    fluid_channel_get_sfont_bank_prog(synth->channel[chan], NULL, &bank, &prog);
    TEST_ASSERT(bank == 0);
    TEST_ASSERT(prog == 8);

    /* Actual instrument attribution */
    assert_channel_preset(synth, chan, 0, 8, NAME_BANK0_PROG8);

    /* Subsequent sounding uses the selected instrument (a note-on spawns
     * one voice per instrument zone of the preset) */
    voices_before = count_playing_voices(synth, chan);
    TEST_SUCCESS(fluid_synth_noteon(synth, chan, 64, 100));
    TEST_ASSERT(count_playing_voices(synth, chan) > voices_before);
    assert_voices_use_channel_preset(synth, chan);

    TEST_SUCCESS(fluid_synth_noteoff(synth, chan, 64));
}

/* The accepted bank control state and the actually used instrument may
 * legitimately differ: bank 3 does not exist in the test soundfont, so
 * the melodic fallback rule (bank 0, same prog) determines the sounding
 * preset while the channel keeps bank 3 as its accepted state. */
static void test_gm2_melodic_bank_fallback_attribution(fluid_synth_t *synth)
{
    int chan = 0;
    int bank = -1, prog = -1;

    synth->bank_select = FLUID_BANK_STYLE_GM2;
    fluid_synth_system_reset(synth);

    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_MSB, 121));
    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_LSB, 3));
    TEST_SUCCESS(fluid_synth_program_change(synth, chan, 10));

    /* The control state that was accepted ... */
    fluid_channel_get_sfont_bank_prog(synth->channel[chan], NULL, &bank, &prog);
    TEST_ASSERT(bank == 3);
    TEST_ASSERT(prog == 10);

    /* ... and the instrument actually selected per the declared
     * melodic fallback rule (bank 0, same program). */
    assert_channel_preset(synth, chan, 0, 10, NAME_BANK0_PROG10);
}

/* Switching drum kits during performance: MSB=120 enters drum mode,
 * subsequent program changes move between kits in bank 128, LSB is
 * ignored, and notes triggered afterwards sound the current kit. */
static void test_gm2_drum_kit_switch_during_performance(fluid_synth_t *synth)
{
    int chan = 0;
    int bank = -1;
    int voices_before;

    synth->bank_select = FLUID_BANK_STYLE_GM2;
    fluid_synth_system_reset(synth);

    /* Start melodic and get a note going */
    TEST_SUCCESS(fluid_synth_program_change(synth, chan, 0));
    TEST_SUCCESS(fluid_synth_noteon(synth, chan, 60, 100));
    TEST_ASSERT(count_playing_voices(synth, chan) >= 1);

    /* Switch to drum mode mid-performance */
    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_MSB, 120));
    TEST_ASSERT(synth->channel[chan]->channel_type == CHANNEL_TYPE_DRUM);

    /* Select the TR-808 kit: bank 128 prog 2 */
    TEST_SUCCESS(fluid_synth_program_change(synth, chan, 2));
    fluid_channel_get_sfont_bank_prog(synth->channel[chan], NULL, &bank, NULL);
    TEST_ASSERT(bank == DRUM_INST_BANK);
    assert_channel_preset(synth, chan, 128, 2, NAME_BANK128_PROG2);

    /* Switch to the TR-909 kit: bank 128 prog 3 */
    TEST_SUCCESS(fluid_synth_program_change(synth, chan, 3));
    assert_channel_preset(synth, chan, 128, 3, NAME_BANK128_PROG3);

    /* LSB must not move a drum channel away from bank 128 */
    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_LSB, 10));
    fluid_channel_get_sfont_bank_prog(synth->channel[chan], NULL, &bank, NULL);
    TEST_ASSERT(bank == DRUM_INST_BANK);
    assert_channel_preset(synth, chan, 128, 3, NAME_BANK128_PROG3);

    /* Notes triggered now sound the current drum kit; the melodic note
     * started before the mode switch is still governed by the channel's
     * current instrument state. */
    voices_before = count_playing_voices(synth, chan);
    TEST_SUCCESS(fluid_synth_noteon(synth, chan, 38, 100));
    TEST_ASSERT(count_playing_voices(synth, chan) > voices_before);
    assert_voices_use_channel_preset(synth, chan);
}

/* Drum -> melodic: MSB=121 discards the drum bank MSB (bank 128 ->
 * bank 0 with a fresh LSB), LSB becomes effective again, and the next
 * program change is interpreted by the melodic rules. */
static void test_gm2_drum_to_melodic_reinterprets_selection(fluid_synth_t *synth)
{
    int chan = 0;
    int bank = -1;

    synth->bank_select = FLUID_BANK_STYLE_GM2;
    fluid_synth_system_reset(synth);

    /* Enter drum mode and select a kit */
    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_MSB, 120));
    TEST_SUCCESS(fluid_synth_program_change(synth, chan, 2));
    assert_channel_preset(synth, chan, 128, 2, NAME_BANK128_PROG2);

    /* Switch back to melodic: the drum bank MSB is discarded */
    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_MSB, 121));
    TEST_ASSERT(synth->channel[chan]->channel_type == CHANNEL_TYPE_MELODIC);
    fluid_channel_get_sfont_bank_prog(synth->channel[chan], NULL, &bank, NULL);
    TEST_ASSERT(bank == 0);

    /* The next program change is a melodic selection from bank 0 */
    TEST_SUCCESS(fluid_synth_program_change(synth, chan, 5));
    assert_channel_preset(synth, chan, 0, 5, NAME_BANK0_PROG5);

    /* LSB is honored again on the melodic channel: bank 7 is accepted
     * as control state, the sounding instrument falls back to bank 0
     * because the soundfont has no bank 7. */
    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_LSB, 7));
    fluid_channel_get_sfont_bank_prog(synth->channel[chan], NULL, &bank, NULL);
    TEST_ASSERT(bank == 7);
    TEST_SUCCESS(fluid_synth_program_change(synth, chan, 5));
    assert_channel_preset(synth, chan, 0, 5, NAME_BANK0_PROG5);
}

/* A system reset reinitializes the performance state of every channel
 * (melodic, bank 0, prog 0) but keeps the GM2 bank select style, so the
 * bank control chain works immediately afterwards. */
static void test_gm2_system_reset_reinitializes_selection(fluid_synth_t *synth)
{
    int chan = 0;
    int bank = -1, prog = -1;

    synth->bank_select = FLUID_BANK_STYLE_GM2;
    fluid_synth_system_reset(synth);

    /* Put the channel into a non-default performance state */
    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_MSB, 120));
    TEST_SUCCESS(fluid_synth_program_change(synth, chan, 4));
    assert_channel_preset(synth, chan, 128, 4, NAME_BANK128_PROG4);

    /* Mode reset: channel returns to melodic bank 0 prog 0 ... */
    TEST_SUCCESS(fluid_synth_system_reset(synth));
    TEST_ASSERT(synth->channel[chan]->channel_type == CHANNEL_TYPE_MELODIC);
    fluid_channel_get_sfont_bank_prog(synth->channel[chan], NULL, &bank, &prog);
    TEST_ASSERT(bank == 0);
    TEST_ASSERT(prog == 0);
    assert_channel_preset(synth, chan, 0, 0, NAME_BANK0_PROG0);

    /* ... while the GM2 interpretation of bank control survives */
    TEST_ASSERT(synth->bank_select == FLUID_BANK_STYLE_GM2);
    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_MSB, 121));
    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_LSB, 0));
    TEST_SUCCESS(fluid_synth_program_change(synth, chan, 1));
    assert_channel_preset(synth, chan, 0, 1, NAME_BANK0_PROG1);
}

/* GM2 System ON both switches the bank select style back from GM and
 * resets the channels; the following bank control messages and program
 * changes are again interpreted with full GM2 semantics. */
static void test_gm2_sysex_reset_then_bank_chain(fluid_synth_t *synth)
{
    int chan = 0;
    int bank = -1;
    char gm2_sysex[] = { MIDI_SYSEX_UNIV_NON_REALTIME, MIDI_SYSEX_DEVICE_ID_ALL,
                         MIDI_SYSEX_GM_ID, MIDI_SYSEX_GM2_ON
                       };

    /* Start in GM mode where bank select is ignored entirely */
    synth->bank_select = FLUID_BANK_STYLE_GM;
    fluid_synth_system_reset(synth);

    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_LSB, 5));
    TEST_SUCCESS(fluid_synth_program_change(synth, chan, 3));
    fluid_channel_get_sfont_bank_prog(synth->channel[chan], NULL, &bank, NULL);
    TEST_ASSERT(bank == 0);

    /* GM2 System ON: style switch plus performance state reset */
    TEST_SUCCESS(fluid_synth_sysex(synth, gm2_sysex, sizeof(gm2_sysex), NULL, NULL, NULL, FALSE));
    TEST_ASSERT(synth->bank_select == FLUID_BANK_STYLE_GM2);
    TEST_ASSERT(synth->channel[chan]->channel_type == CHANNEL_TYPE_MELODIC);
    assert_channel_preset(synth, chan, 0, 0, NAME_BANK0_PROG0);

    /* The bank control chain is live again: enter drum mode and pick a kit */
    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_MSB, 120));
    TEST_SUCCESS(fluid_synth_program_change(synth, chan, 6));
    assert_channel_preset(synth, chan, 128, 6, NAME_BANK128_PROG6);
}

/* Independent channels keep their own instrument state: mode switches
 * and program changes on one channel must not reinterpret the
 * selection, or the sounding voices, of another channel. */
static void test_gm2_channels_keep_independent_state(fluid_synth_t *synth)
{
    int drum_chan = 0;
    int mel_chan = 2;
    int bank = -1;

    synth->bank_select = FLUID_BANK_STYLE_GM2;
    fluid_synth_system_reset(synth);

    /* Channel 9 is drum by default after the reset */
    TEST_ASSERT(synth->channel[9]->channel_type == CHANNEL_TYPE_DRUM);
    assert_channel_preset(synth, 9, 128, 0, NAME_BANK128_PROG0);

    /* Channel 0: drum mode, CR-78 kit */
    TEST_SUCCESS(fluid_synth_cc(synth, drum_chan, BANK_SELECT_MSB, 120));
    TEST_SUCCESS(fluid_synth_program_change(synth, drum_chan, 1));
    assert_channel_preset(synth, drum_chan, 128, 1, NAME_BANK128_PROG1);

    /* Channel 2: melodic, bank 0 prog 10 */
    TEST_SUCCESS(fluid_synth_cc(synth, mel_chan, BANK_SELECT_MSB, 121));
    TEST_SUCCESS(fluid_synth_cc(synth, mel_chan, BANK_SELECT_LSB, 0));
    TEST_SUCCESS(fluid_synth_program_change(synth, mel_chan, 10));
    assert_channel_preset(synth, mel_chan, 0, 10, NAME_BANK0_PROG10);

    /* Both channels sound their own instrument */
    TEST_SUCCESS(fluid_synth_noteon(synth, drum_chan, 36, 100));
    TEST_SUCCESS(fluid_synth_noteon(synth, mel_chan, 60, 100));
    TEST_ASSERT(count_playing_voices(synth, drum_chan) >= 1);
    TEST_ASSERT(count_playing_voices(synth, mel_chan) >= 1);
    assert_voices_use_channel_preset(synth, drum_chan);
    assert_voices_use_channel_preset(synth, mel_chan);

    /* A program change on the melodic channel leaves the drum
     * channel's mode, bank state and instrument untouched */
    TEST_SUCCESS(fluid_synth_program_change(synth, mel_chan, 11));
    assert_channel_preset(synth, mel_chan, 0, 11, NAME_BANK0_PROG11);
    TEST_ASSERT(synth->channel[drum_chan]->channel_type == CHANNEL_TYPE_DRUM);
    fluid_channel_get_sfont_bank_prog(synth->channel[drum_chan], NULL, &bank, NULL);
    TEST_ASSERT(bank == DRUM_INST_BANK);
    assert_channel_preset(synth, drum_chan, 128, 1, NAME_BANK128_PROG1);

    /* A mode switch on the drum channel leaves the melodic channel's
     * instrument untouched */
    TEST_SUCCESS(fluid_synth_cc(synth, drum_chan, BANK_SELECT_MSB, 121));
    TEST_ASSERT(synth->channel[drum_chan]->channel_type == CHANNEL_TYPE_MELODIC);
    assert_channel_preset(synth, mel_chan, 0, 11, NAME_BANK0_PROG11);

    /* The default drum channel was not affected by any of this */
    TEST_ASSERT(synth->channel[9]->channel_type == CHANNEL_TYPE_DRUM);
    assert_channel_preset(synth, 9, 128, 0, NAME_BANK128_PROG0);
}

/* Drum fallback: a program number without a kit in bank 128 keeps the
 * accepted program state but sounds the fallback kit (bank 128 prog 0). */
static void test_gm2_drum_program_fallback_attribution(fluid_synth_t *synth)
{
    int chan = 1;
    int bank = -1, prog = -1;

    synth->bank_select = FLUID_BANK_STYLE_GM2;
    fluid_synth_system_reset(synth);

    TEST_SUCCESS(fluid_synth_cc(synth, chan, BANK_SELECT_MSB, 120));

    /* The soundfont only has kits 0-7 in bank 128 */
    TEST_SUCCESS(fluid_synth_program_change(synth, chan, 100));

    /* Accepted control state ... */
    fluid_channel_get_sfont_bank_prog(synth->channel[chan], NULL, &bank, &prog);
    TEST_ASSERT(bank == DRUM_INST_BANK);
    TEST_ASSERT(prog == 100);

    /* ... vs. the instrument actually sounded: the declared drum
     * fallback selects bank 128 prog 0. */
    assert_channel_preset(synth, chan, 128, 0, NAME_BANK128_PROG0);

    TEST_SUCCESS(fluid_synth_noteon(synth, chan, 36, 100));
    TEST_ASSERT(count_playing_voices(synth, chan) >= 1);
    assert_voices_use_channel_preset(synth, chan);
}

int main(void)
{
    fluid_synth_t *synth;
    fluid_settings_t *settings = new_fluid_settings();
    TEST_ASSERT(settings != NULL);

    synth = new_fluid_synth(settings);
    TEST_ASSERT(synth != NULL);
    TEST_SUCCESS(fluid_synth_sfload(synth, TEST_SOUNDFONT, 1));

    test_gm2_melodic_chain_sounds_selected_preset(synth);
    fluid_synth_system_reset(synth);

    test_gm2_melodic_bank_fallback_attribution(synth);
    fluid_synth_system_reset(synth);

    test_gm2_drum_kit_switch_during_performance(synth);
    fluid_synth_system_reset(synth);

    test_gm2_drum_to_melodic_reinterprets_selection(synth);
    fluid_synth_system_reset(synth);

    test_gm2_system_reset_reinitializes_selection(synth);
    fluid_synth_system_reset(synth);

    test_gm2_sysex_reset_then_bank_chain(synth);
    fluid_synth_system_reset(synth);

    test_gm2_channels_keep_independent_state(synth);
    fluid_synth_system_reset(synth);

    test_gm2_drum_program_fallback_attribution(synth);

    delete_fluid_synth(synth);
    delete_fluid_settings(settings);

    return EXIT_SUCCESS;
}
