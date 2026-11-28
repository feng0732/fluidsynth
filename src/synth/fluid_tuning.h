/* FluidSynth - A Software Synthesizer
 *
 * Copyright (C) 2003  Peter Hanappe and others.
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

  More information about micro tuning can be found at:

  https://www.midi.org/about-midi/tuning.htm
  https://www.midi.org/about-midi/tuning-scale.htm
  https://www.midi.org/about-midi/tuning_extens.htm

*/

#ifndef _FLUID_TUNING_H
#define _FLUID_TUNING_H

#include "fluidsynth_priv.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _fluid_tuning_t
{
    char *name;
    int bank;
    int prog;
    double pitch[128];  /* the pitch of every key, in cents */
    fluid_atomic_int_t refcount;         /* Tuning reference count */
};

/* One tuning scale table as captured in a state snapshot. */
typedef struct _fluid_tuning_snapshot_scale_t
{
    int bank;           /* tuning bank of this scale */
    int prog;           /* tuning program of this scale */
    char *name;         /* scale label, owned by the snapshot */
    double pitch[128];  /* absolute pitch in cents for every key */
} fluid_tuning_snapshot_scale_t;

/* Current tuning selection of one MIDI channel. */
typedef struct _fluid_tuning_snapshot_channel_t
{
    int bank;           /* selected tuning bank (meaningless if has_tuning is FALSE) */
    int prog;           /* selected tuning program (meaningless if has_tuning is FALSE) */
    int has_tuning;     /* TRUE if the channel is bound to a scale table at all */
    int scale_index;    /* index into the snapshot's scale array, or -1 if unbound */
} fluid_tuning_snapshot_channel_t;

/* One note that was actually sounding when the snapshot was taken. */
typedef struct _fluid_tuning_snapshot_voice_t
{
    int channel;        /* MIDI channel of the voice */
    int key;            /* key of the originating noteon event */
    int actual_key;     /* effective key, honoring a fixed key generator */
    double pitch;       /* tuning-derived pitch in absolute cents, without bend/modulation */
    unsigned int id;    /* voice id, useful for correlating with callbacks */
} fluid_tuning_snapshot_voice_t;

/*
 * Immutable copy of the MIDI Tuning Standard state. It owns all of its
 * storage, so it stays valid after the synth changes or is deleted, until it
 * is released with fluid_tuning_snapshot_free().
 */
struct _fluid_tuning_snapshot_t
{
    int scale_count;
    fluid_tuning_snapshot_scale_t *scales;
    int channel_count;
    fluid_tuning_snapshot_channel_t *channels;
    int voice_count;
    fluid_tuning_snapshot_voice_t *voices;
};

fluid_tuning_snapshot_t *new_fluid_tuning_snapshot(int scale_count, int channel_count,
        int voice_count);
void delete_fluid_tuning_snapshot(fluid_tuning_snapshot_t *snapshot);

fluid_tuning_t *new_fluid_tuning(const char *name, int bank, int prog);
void delete_fluid_tuning(fluid_tuning_t *tuning);
fluid_tuning_t *fluid_tuning_duplicate(fluid_tuning_t *tuning);
void fluid_tuning_ref(fluid_tuning_t *tuning);
int fluid_tuning_unref(fluid_tuning_t *tuning, int count);

int fluid_tuning_set_name(fluid_tuning_t *tuning, const char *name);
char *fluid_tuning_get_name(fluid_tuning_t *tuning);

#define fluid_tuning_get_bank(_t) ((_t)->bank)
#define fluid_tuning_get_prog(_t) ((_t)->prog)

void fluid_tuning_set_pitch(fluid_tuning_t *tuning, int key, double pitch);
#define fluid_tuning_get_pitch(_t, _key) ((_t)->pitch[_key])

void fluid_tuning_set_octave(fluid_tuning_t *tuning, const double *pitch_deriv);

void fluid_tuning_set_all(fluid_tuning_t *tuning, const double *pitch);
#define fluid_tuning_get_all(_t) (&(_t)->pitch[0])

#ifdef __cplusplus
}
#endif

#endif /* _FLUID_TUNING_H */
