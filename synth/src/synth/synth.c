#include "synth.h"

#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../param_util.h"
#include "../util.h"

#define TICKS_PER_ARPEGGIO 3
#define GET_VOICE(voice_list, size, idx)                                       \
    ((inst_base_voice_s *)((uint8_t *)(voice_list) + (idx) * (size)))
#define CHORD_INDEX_INACTIVE UINT8_MAX

#define ARPEGGIO_PATTERN_COUNT 8
typedef struct {
    uint8_t length;
    uint8_t pitches[8]; // 8 is the maximum length of the array
} arpeggio_pattern_s;
static const arpeggio_pattern_s arpeggio_patterns[ARPEGGIO_PATTERN_COUNT];
static const arpeggio_pattern_s normal_two_note_arpeggio;

static const double arpeggio_speed_scale[ARPEGGIO_SPEED_SETTING_COUNT + 1] = {
    0,   0.0625, 0.125, 0.2, 0.25, 1.0 / 3, 0.4, 0.5, 2.0 / 3, 0.75, 0.8,
    0.9, 1,      1.1,   1.2, 1.3,  1.4,     1.5, 1.6, 1.7,     1.8,  1.9,
    2,   2.1,    2.2,   2.3, 2.4,  2.5,     2.6, 2.7, 2.8,     2.9,  3,
    3.1, 3.2,    3.3,   3.4, 3.5,  3.6,     3.7, 3.8, 3.9,     4,    4.15,
    4.3, 4.5,    4.8,   5,   5.5,  6,       8,

    8.0 // dummy value in edge case for interpolation
};

void bbxs__inst_init(bbxs_context_s *ctx, bbxs_synth_s *inst,
                     bbxs_synth_type_e type) {
    *inst = (bbxs_synth_s){.type = type,
                           .ctx = ctx,
                           .sample_rate = 0.0,

                           .fade_in = 0.0,
                           .fade_out = 0.0,
                           .arpeggio_speed = 12,

                           .active_chord_id = CHORD_INDEX_INACTIVE,
                           .last_active_chord_id = CHORD_INDEX_INACTIVE};

    for (int i = 0; i < BBXS_FILTER_GROUP_COUNT; i++) {
        inst->note_filter.gain_idx[i] = BBXS_FILTER_GAIN_CENTER;
        inst->note_filter.freq_idx[i] = 20;
    }
}

// double calc_pitch_expression(double pitch) {
//     return pow(2.0, -(pitch - EXPRESSION_REFERENCE_PITCH) / PITCH_DAMPING);
// }

double bbxs__note_size_to_volume_mult(double size) {
    return pow(max(0.0, size) / NOTE_SIZE_MAX, 1.5);
}

static const double vibrato_normal_periods_secs[1] = {0.14};
static const double vibrato_shaky_periods_secs[3] = {0.11, 1.618 * 0.11,
                                                     3 * 0.11};

typedef struct {
    int size_periods_secs;
    const double *periods_secs;
} vibrato_type_def_s;

static const vibrato_type_def_s vibrato_types[2] = {
    {.size_periods_secs = 1, .periods_secs = vibrato_normal_periods_secs},
    {.size_periods_secs = 3, .periods_secs = vibrato_shaky_periods_secs}};

double bbxs__get_lfo_amplitude(bbxs_vibrato_type_e type, double secs_into_bar) {
    assert(0 <= type && type <= 1);

    double effect = 0.0;
    vibrato_type_def_s type_config = vibrato_types[type];
    for (int i = 0; i < type_config.size_periods_secs; i++) {
        const double vibrato_period_secs = type_config.periods_secs[i];
        effect += sin(PI2 * secs_into_bar / vibrato_period_secs);
    }
    return effect;
}

// get list of voices in a chord, sorted by ascending chord index
static uint8_t
get_chord_list(inst_base_voice_s voices[BBXS_SYNTH_MAX_VOICES],
               size_t sizeof_voice, uint8_t chord_id,
               inst_base_voice_s *out_list[BBXS_SYNTH_MAX_VOICES]) {
    uint8_t length = 0;

    // first, add voices of the same chord id to the list
    for (int j = 0; j < BBXS_SYNTH_MAX_VOICES; ++j) {
        inst_base_voice_s *v = GET_VOICE(voices, sizeof_voice, j);
        if (v->chord_id == chord_id && voice_is_active(v)) {
            out_list[length++] = v;
        }
    }

    // then, sort the list (insertion sort)
    for (uint8_t j = 1; j < length; j++) {
        for (uint8_t k = j;
             k > 0 && out_list[k]->chord_index < out_list[k - 1]->chord_index;
             --k) {
            inst_base_voice_s *tmp = out_list[k];
            out_list[k] = out_list[k - 1];
            out_list[k - 1] = tmp;
        }
    }

    return length;
}

bbxs_voice_id bbxs__trigger_voice(bbxs_synth_s *inst, void *voices,
                                  size_t sizeof_voice, int key, double velocity,
                                  int32_t length, bool *continuation) {
    if (key < 0) key = 0;

    bool use_note_size = isnan(velocity);
    if (!use_note_size) {
        if (velocity < 0.0)
            velocity = 0.0;
        else if (velocity > 1.0)
            velocity = 1.0;
    }

    if (continuation) *continuation = false;

    int voice_index = 0;
    int voice_index_to_shadow = -1;
    uint8_t chord_id;
    uint8_t chord_index;

    // find free voice index
    for (int i = 0; i < BBXS_SYNTH_MAX_VOICES; ++i) {
        if (voice_is_triggered(GET_VOICE(voices, sizeof_voice, i))) continue;
        voice_index = i;
        break;
    }

    if (inst->chord_type == BBXS_CHORD_TYPE_SIMULTANEOUS &&
        inst->transition_type == BBXS_TRANSITION_TYPE_NORMAL) {
        // no chord tracking needs to be done
        chord_index = 0;
        chord_id = (uint8_t)voice_index;
    } else {
        bool last_chord_just_released =
            inst->active_chord_id == CHORD_INDEX_INACTIVE &&
            inst->last_active_chord_id != CHORD_INDEX_INACTIVE;

        // chord continuation:
        // find the first chord index not used by
        // a released voice. if a release-triggered but not actually
        // released voice with the same index is found, then reuse that
        // voice. otherwise, continue on and make a new voice.
        if (last_chord_just_released &&
            inst->transition_type != BBXS_TRANSITION_TYPE_NORMAL) {
            inst->chord_continuation = true;
        }

        // if no chord is active, find unused chord index
        // otherwise, chord id will be the active chord id
        // (obviously trading cpu for memory here)
        // hmm... guess i could make a lookup table with the size of
        // BBXS_SYNTH_MAX_VOICES hmm... Maybe i'll do that later i don't really
        // care right now.
        if (inst->active_chord_id == CHORD_INDEX_INACTIVE &&
            !inst->chord_continuation) {
            chord_id = 0;
            chord_index = 0;
            while (true) {
                bool need_rescan = false;

                for (int i = 0; i < BBXS_SYNTH_MAX_VOICES; ++i) {
                    inst_base_voice_s *voice =
                        GET_VOICE(voices, sizeof_voice, i);
                    if (!voice_is_active(voice)) continue;
                    if (voice->chord_id == chord_id) {
                        ++chord_id;
                        need_rescan = true;
                    }
                }

                if (!need_rescan) break;
            }

            inst->active_chord_id = chord_id;
        } else {
            chord_id = inst->chord_continuation ? inst->last_active_chord_id
                                                : inst->active_chord_id;

            // find max used chord index, and set this
            // voice's chord index to be that plus one
            // (it should already be contiguous)
            bool did_find = false;
            chord_index = 0;
            for (int i = 0; i < BBXS_SYNTH_MAX_VOICES; ++i) {
                inst_base_voice_s *voice = GET_VOICE(voices, sizeof_voice, i);
                if (voice_is_active(voice) && !voice_is_releasedt(voice) &&
                    voice->chord_id == chord_id) {
                    if (voice->chord_index >= chord_index) {
                        did_find = true;
                        chord_index = voice->chord_index;
                    }
                }
            }

            if (did_find) chord_index++;

            // chord continuation:
            // find the first chord index not used by
            // a released voice. if a release-triggered but not actually
            // released voice with the same index is found, then reuse that
            // voice. otherwise, continue on and make a new voice.
            if (inst->chord_continuation) {
                for (int i = 0; i < BBXS_SYNTH_MAX_VOICES; ++i) {
                    inst_base_voice_s *voice =
                        GET_VOICE(voices, sizeof_voice, i);

                    if ((voice->flags & VOICE_FLAG_RELEASE_TRIGGERED) &&
                        !(voice->flags & VOICE_FLAG_RELEASED) &&
                        voice->chord_id == chord_id &&
                        voice->chord_index == chord_index) {
                        voice_index_to_shadow = i;
                        break;
                    }
                }
            }
        }
    }

    if (continuation) *continuation = voice_index_to_shadow != -1;

    inst_base_voice_s *voice = GET_VOICE(voices, sizeof_voice, voice_index);
    if (voice_index_to_shadow != -1) {
        inst_base_voice_s *shadowed_voice =
            GET_VOICE(voices, sizeof_voice, voice_index_to_shadow);
        memcpy(voice, shadowed_voice, sizeof_voice);
        voice->flags &= ~(VOICE_FLAG_RELEASE_TRIGGERED | VOICE_FLAG_RELEASED);
        voice->key = (uint16_t)key;
        voice->current_key = (double)voice->key;
        voice->note_size = voice->note_size;
        voice->note_length = (int)length;

        if (inst->callbacks.voice_end)
            inst->callbacks.voice_end(inst,
                                      (bbxs_voice_id)voice_index_to_shadow);

        shadowed_voice->flags = 0;

        if (inst->active_effects[BBXS_SYNTHFX_TRANSITION_TYPE])
            switch (inst->transition_type) {
            case BBXS_TRANSITION_TYPE_INTERRUPT:
            case BBXS_TRANSITION_TYPE_SLIDE:
                voice->flags |= VOICE_FLAG_HAS_PREV_NOTE;
                voice->env_computer.flags |= ENV_COMPUTER_FLAG_DO_RESET;

                if (inst->transition_type == BBXS_TRANSITION_TYPE_SLIDE) {
                    voice->prev_pitch = (double)shadowed_voice->key;
                }
                break;

            default:
                break;
            }

    } else {
        *voice = (inst_base_voice_s){.flags = VOICE_FLAG_ACTIVE |
                                              VOICE_FLAG_TRIGGERED,

                                     .chord_id = chord_id,
                                     .chord_index = chord_index,

                                     .key = (uint16_t)key,
                                     .note_size = velocity,
                                     .note_length = (int)length};

        voice->current_key = (double)voice->key;
        if (use_note_size) voice->flags |= VOICE_FLAG_USE_NOTE_SIZE;

        for (int i = 0; i < FILTER_GROUP_COUNT; i++) {
            bbxs__dyn_biquad_reset_output(voice->note_filters + i);
        }

        bbxs__envelope_computer_init(&voice->env_computer, velocity,
                                     inst->mod_x, inst->mod_y, inst->mod_wheel);
    }

    return (bbxs_voice_id)voice_index;
}

void bbxs__release_voice(bbxs_synth_s *inst, void *voices, size_t sizeof_voice,
                         bbxs_voice_id id) {
    inst_base_voice_s *voice = GET_VOICE(voices, sizeof_voice, id);
    if (voice_is_triggered(voice) && voice_is_active(voice) &&
        !voice_is_releasedt(voice)) {
        voice->flags |= VOICE_FLAG_RELEASE_TRIGGERED;

        // release chord if this is the last note in it
        bool release_chord = true;
        const uint8_t chord_id = voice->chord_id;
        for (int j = 0; j < BBXS_SYNTH_MAX_VOICES; j++) {
            inst_base_voice_s *v = GET_VOICE(voices, sizeof_voice, j);
            if (voice_is_active(v) && !voice_is_releasedt(v) &&
                v->chord_id == chord_id) {
                release_chord = false;
                break;
            }
        }

        if (release_chord) {
            inst->active_chord_id = CHORD_INDEX_INACTIVE;
        }
    }
}

void bbxs__release_all_voices(bbxs_synth_s *inst, void *voices,
                              size_t sizeof_voice) {
    for (bbxs_voice_id i = 0; i < BBXS_SYNTH_MAX_VOICES; i++) {
        inst_base_voice_s *voice = GET_VOICE(voices, sizeof_voice, i);
        if ((voice_is_triggered(voice) || voice_is_active(voice)) &&
            !voice_is_releasedt(voice)) {
            bbxs__release_voice(inst, voices, sizeof_voice, i);
        }
    }
}

static void compute_voice_pre(inst_base_voice_s *const voice,
                              voice_compute_s *compute_struct) {
    const voice_compute_constants_s *const compute_data =
        &compute_struct->constants;
    const bbxs_synth_s *const inst = compute_data->inst;

    const double sample_len = compute_struct->varying.sample_len =
        1.f / compute_data->sample_rate;
    const double samples_per_tick = compute_struct->varying.samples_per_tick =
        compute_data->samples_per_tick;
    const double rounded_samples_per_tick =
        compute_struct->varying.rounded_samples_per_tick =
            ceil(samples_per_tick);

    voice->time_ticks = voice->time2_ticks;
    voice->time2_ticks = voice->time_ticks + 1;
    voice->time_secs = voice->time2_secs;
    voice->time2_secs =
        voice->time_secs + samples_per_tick / compute_data->sample_rate;

    // const double ticks_into_bar = compute_data.cur_beat * PARTS_PER_BEAT /
    // TICKS_PER_PART; const double part_time_start = (double)ticks_into_bar /
    // TICKS_PER_PART; const double part_time_end = (double)(ticks_into_bar + 1)
    // / TICKS_PER_PART;

    // on the note's first tick, the previous value of note size is undefined.
    // thus, it is set to NaN at that time to indicate that the envelope
    // computer should not interpolate.
    if (isnan(voice->note_size)) {
        voice->env_computer.note_size[1] = voice->env_computer.note_size[0] =
            compute_data->note_size;
    }

    bbxs__update_envelope_modulation(
        &voice->env_computer, compute_data->note_size, compute_data->mod_x,
        compute_data->mod_y, compute_data->mod_w);
    bbxs__compute_envelopes(inst, &voice->env_computer, compute_data->cur_beat,
                            voice->time_secs, samples_per_tick * sample_len);

    double interval_start = 0.0;
    double interval_end = 0.0;
    double fade_expr_start = 1.0;
    double fade_expr_end = 1.0;

    // handle slide transition
    if (voice->env_computer.flags & ENV_COMPUTER_FLAG_IS_SLIDING) {
        const double cur_pitch = (double)voice->key;
        double pitch_diff = voice->prev_pitch - cur_pitch;

        const double start =
            pitch_diff * (1.0 - voice->env_computer.slide_ratio_start);
        const double end =
            pitch_diff * (1.0 - voice->env_computer.slide_ratio_end);

        interval_start += start;
        interval_end += end;
    }

    // fade in/out
    const double fade_in_secs = bbxs__secs_fade_in(compute_data->fade_in);
    const uint8_t released = compute_struct->_released =
        voice->time_secs >= fade_in_secs && voice_is_releasedt(voice);
    if (released) {
        const double ticks = fabs(bbxs__ticks_fade_out(compute_data->fade_out));
        fade_expr_start = bbxs__note_size_to_volume_mult(
            (1.0 - voice->ticks_since_release / ticks) * NOTE_SIZE_MAX);
        fade_expr_end = bbxs__note_size_to_volume_mult(
            (1.0 - (voice->ticks_since_release + 1.0) / ticks) * NOTE_SIZE_MAX);

        // code should be voice->ticks_since_release + 1 >= ticks
        // but i decide to end it one tick earlier to mitigate release click.
        // How tf does beepbox not have that.
        if (voice->ticks_since_release >= ticks) {
            voice->flags |= VOICE_FLAG_IS_ON_LAST_TICK;
        }
    } else if (!(voice->flags & VOICE_FLAG_HAS_PREV_NOTE)) {
        // fade in beginning of note
        if (fade_in_secs > 0) {
            fade_expr_start *= min(1.0, voice->time_secs / fade_in_secs);
            fade_expr_end *= min(1.0, voice->time2_secs / fade_in_secs);
        }
    }

    // pitch shift
    if (inst->active_effects[BBXS_SYNTHFX_PITCH_SHIFT]) {
        const double env_start =
            voice->env_computer.envelope_starts[BBXS_ENV_INDEX_PITCH_SHIFT];
        const double env_end =
            voice->env_computer.envelope_ends[BBXS_ENV_INDEX_PITCH_SHIFT];

        interval_start += inst->pitch_shift * env_start;
        interval_end += inst->pitch_shift * env_end;
    }

    // detune
    if (inst->active_effects[BBXS_SYNTHFX_DETUNE]) {
        const double env_start =
            voice->env_computer.envelope_starts[BBXS_ENV_INDEX_DETUNE];
        const double env_end =
            voice->env_computer.envelope_ends[BBXS_ENV_INDEX_DETUNE];

        interval_start += inst->detune * env_start / 100.0;
        interval_end += inst->detune * env_end / 100.0;
    }

    // vibrato
    if (inst->active_effects[BBXS_SYNTHFX_VIBRATO]) {
        const bbxs_vibrato_params_s vibrato_params =
            *compute_data->vibrato_params;

        int delay_ticks = vibrato_params.delay * 2;

        // i don't get the calculations beepbox/jummbox does.
        // i just did my own thing. It sounds the same i think.
        //double vibrato_phase_tick =
        //    compute_data->cur_beat * PARTS_PER_BEAT * TICKS_PER_PART;
        //vibrato_phase_tick *= vibrato_params.speed;

        const double vibrato_time_start = inst->vibrato_time_start;
        const double vibrato_time_end = inst->vibrato_time_end;

        double vibrato_start;
        if (voice->flags & VOICE_FLAG_HAS_PREV_VIBRATO) {
            vibrato_start = voice->prev_vibrato;
        } else {
            double lfo_start = bbxs__get_lfo_amplitude(vibrato_params.type,
                                                       vibrato_time_start);
            const double vibrato_depth_envelope_start =
                voice->env_computer
                    .envelope_starts[BBXS_ENV_INDEX_VIBRATO_DEPTH];
            vibrato_start =
                vibrato_params.depth * lfo_start * vibrato_depth_envelope_start;

            if (delay_ticks > 0.0) {
                const int ticks_until_vibrato_start =
                    delay_ticks - voice->time_ticks;
                vibrato_start *=
                    max(0.0, min(1.0, 1.0 - ticks_until_vibrato_start / 2.0));
            }
        }

        double lfo_end =
            bbxs__get_lfo_amplitude(vibrato_params.type, vibrato_time_end);
        const double vibrato_depth_envelope_end =
            voice->env_computer.envelope_ends[BBXS_ENV_INDEX_VIBRATO_DEPTH];
        double vibrato_end =
            vibrato_params.depth * lfo_end * vibrato_depth_envelope_end;
        if (delay_ticks > 0.0) {
            const int ticks_until_vibrato_end =
                delay_ticks - voice->time2_ticks;
            vibrato_end *=
                max(0.0, min(1.0, 1.0 - ticks_until_vibrato_end / 2.0));
        }

        voice->flags |= VOICE_FLAG_HAS_PREV_VIBRATO;
        voice->prev_vibrato = vibrato_end;

        interval_start += vibrato_start;
        interval_end += vibrato_end;
    }

    // note filter
    double note_filter_expression =
        voice->env_computer.lp_cutoff_decay_volume_compensation;
    voice->filters_enabled = inst->active_effects[BBXS_SYNTHFX_NOTE_FILTER];
    if (voice->filters_enabled) {
        // get modulation for all freqs
        const double note_all_freqs_envelope_start =
            voice->env_computer
                .envelope_starts[BBXS_ENV_INDEX_NOTE_FILTER_ALL_FREQS];
        const double note_all_freqs_envelope_end =
            voice->env_computer
                .envelope_ends[BBXS_ENV_INDEX_NOTE_FILTER_ALL_FREQS];

        for (int i = 0; i < FILTER_GROUP_COUNT; i++) {
            const filter_group_s *filter_group_start = &inst->last_note_filter;
            const filter_group_s *filter_group_end = &inst->note_filter;

            // If switching dot type, do it all at once and do not try to
            // interpolate since no valid interpolation exists.
            if (filter_group_start->type[i] != filter_group_end->type[i]) {
                filter_group_start = filter_group_end;
            }

            if (filter_group_start->type[i] == BBXS_FILTER_TYPE_OFF) {
                voice->note_filters[i].enabled = FALSE;
            } else {
                // get freq modulation
                const double note_freq_envelope_start =
                    voice->env_computer
                        .envelope_starts[BBXS_ENV_INDEX_NOTE_FILTER_FREQ0 + i];
                const double note_freq_envelope_end =
                    voice->env_computer
                        .envelope_ends[BBXS_ENV_INDEX_NOTE_FILTER_FREQ0 + i];

                // get gain modulation
                const double note_peak_envelope_start =
                    voice->env_computer
                        .envelope_starts[BBXS_ENV_INDEX_NOTE_FILTER_GAIN0 + i];
                const double note_peak_envelope_end =
                    voice->env_computer
                        .envelope_ends[BBXS_ENV_INDEX_NOTE_FILTER_GAIN0 + i];

                voice->note_filters[i].enabled = TRUE;

                filter_coefs_s start_coefs = bbxs__filter_to_coefficients(
                    filter_group_start, i, compute_data->sample_rate,
                    note_all_freqs_envelope_start * note_freq_envelope_start,
                    note_peak_envelope_start);

                filter_coefs_s end_coefs = bbxs__filter_to_coefficients(
                    filter_group_end, i, compute_data->sample_rate,
                    note_all_freqs_envelope_end * note_freq_envelope_end,
                    note_peak_envelope_end);

                bbxs__dyn_biquad_load(&voice->note_filters[i], start_coefs,
                                      end_coefs, 1.0 / rounded_samples_per_tick,
                                      filter_group_start->type[i] ==
                                          BBXS_FILTER_TYPE_LP);

                note_filter_expression *=
                    bbxs__filter_get_volume_compensation_mult(
                        filter_group_start, i);
            }
        }
    }

    if (note_filter_expression > 3.0) note_filter_expression = 3.0;

    const double expr_start =
        note_filter_expression * fade_expr_start *
        voice->env_computer.envelope_starts[BBXS_ENV_INDEX_NOTE_VOLUME];
    const double expr_end =
        note_filter_expression * fade_expr_end *
        voice->env_computer.envelope_ends[BBXS_ENV_INDEX_NOTE_VOLUME];

    compute_struct->varying.expr_start = expr_start;
    compute_struct->varying.expr_end = expr_end;
    compute_struct->varying.interval_start = interval_start;
    compute_struct->varying.interval_end = interval_end;
}

static void compute_voice_post(inst_base_voice_s *const voice,
                               voice_compute_s *compute_data) {
    if (compute_data->_released) {
        voice->ticks_since_release += 1.0;
        voice->secs_since_release += compute_data->constants.samples_per_tick;
    }
}

void bbxs__inst_tick(bbxs_synth_s *inst, const bbxs_tick_ctx_s *run_ctx,
                     const audio_compute_s *params) {
    const double sample_rate = inst->sample_rate;
    const double sample_len = 1.0 / sample_rate;
    const double beat = run_ctx->beat;

    const double samples_per_tick =
        bbxs__calc_samples_per_tick(run_ctx->bpm, sample_rate);

    // if chord type is disabled, set chord type to simultaneous
    if (!inst->active_effects[BBXS_SYNTHFX_CHORD_TYPE]) {
        inst->chord_type = BBXS_CHORD_TYPE_SIMULTANEOUS;
    }

    // update vibrato lfo
    bbxs_vibrato_params_s vibrato = inst->vibrato;
    bbxs_vibrato_preset_params(inst->vibrato_preset, &vibrato);

    inst->vibrato_time_start = inst->vibrato_time_end;
    inst->vibrato_time_end += samples_per_tick * sample_len * vibrato.speed;

    if (inst->chord_continuation) {
        inst->active_chord_id = inst->last_active_chord_id;
        inst->chord_continuation = false;
    }

    // 1. handle release trigger
    // 2. choke every released note in a chord that is still active
    for (int i = 0; i < BBXS_SYNTH_MAX_VOICES; ++i) {
        inst_base_voice_s *voice =
            GET_VOICE(params->voice_list, params->sizeof_voice, i);
        if (!voice_is_active(voice)) continue;

        // release this note if it has a defined note length, and has
        // not already been released
        if (!voice_is_released(voice) &&
            voice->note_length != BBXS_NOTE_LENGTH_UNKNOWN &&
            voice->time_ticks == voice->note_length) {
            bbxs_synth_end_note(inst, (bbxs_voice_id)i);
        }

        // handle release trigger
        if (voice->flags & VOICE_FLAG_RELEASE_TRIGGERED) {
            voice->flags |= VOICE_FLAG_RELEASED;
            voice->flags &= ~VOICE_FLAG_RELEASE_TRIGGERED;
        }

        // choke every released note in a chord that is still active
        if (voice_is_released(voice) &&
            voice->chord_id == inst->active_chord_id) {
            if (inst->callbacks.voice_end) inst->callbacks.voice_end(inst, i);

            voice->flags = 0;

            // readjust chord indices, so that the earliest voice
            // has chord index 0, and that the indices are contiguous
            // it will use insertion sort for this.
            inst_base_voice_s *sort_voice_list[BBXS_SYNTH_MAX_VOICES];
            uint8_t length =
                get_chord_list(params->voice_list, params->sizeof_voice,
                               voice->chord_id, sort_voice_list);

            // finally, reapply voice indices
            // bug?: if the base note is released, then there will be a jump in
            // the signal causing an audible click. but honestly idc, i don't
            // think anyone should be using arpeggio in such a way that that
            // will occur anyway.
            for (uint8_t j = 0; j < length; j++) {
                sort_voice_list[j]->chord_index = j;
            }
        }
    }

    switch (inst->chord_type) {
    case BBXS_CHORD_TYPE_ARPEGGIO:
        for (int i = 0; i < BBXS_SYNTH_MAX_VOICES; ++i) {
            inst_base_voice_s *voice =
                GET_VOICE(params->voice_list, params->sizeof_voice, i);
            if (!voice_is_active(voice) || !voice_is_triggered(voice)) continue;

            // only the first voice of the chord shall be computing, as
            // arpeggio is monophonic
            if (voice->chord_index == 0) {
                voice->flags |= VOICE_FLAG_COMPUTING;
                inst_base_voice_s *sorted_voices[BBXS_SYNTH_MAX_VOICES];
                uint8_t pitch_count =
                    get_chord_list(params->voice_list, params->sizeof_voice,
                                   voice->chord_id, sorted_voices);

                if (pitch_count == 1) {
                    voice->current_key = (double)voice->key;
                } else {
                    const double arpeggio = inst->arp_time / TICKS_PER_ARPEGGIO;
                    uint8_t arpeggio_index;
                    if (pitch_count - 1 >= ARPEGGIO_PATTERN_COUNT) {
                        arpeggio_index = (uint8_t)fmod(arpeggio, pitch_count);
                    } else {
                        const arpeggio_pattern_s *pattern;

                        if (pitch_count == 2 && !inst->fast_two_note_arpeggio) {
                            pattern = &normal_two_note_arpeggio;
                        } else {
                            pattern = &arpeggio_patterns[pitch_count - 1];
                        }

                        arpeggio_index = pattern->pitches[(uint8_t)fmod(
                            arpeggio, pattern->length)];
                    }

                    voice->current_key =
                        (double)sorted_voices[arpeggio_index]->key;
                }
            } else {
                voice->flags &= ~VOICE_FLAG_COMPUTING;
            }
        }
        break;

    case BBXS_CHORD_TYPE_CUSTOM_INTERVAL:
        // TODO: custom interval chord type
        for (int i = 0; i < BBXS_SYNTH_MAX_VOICES; ++i) {
            inst_base_voice_s *voice =
                GET_VOICE(params->voice_list, params->sizeof_voice, i);
            if (!voice_is_active(voice) || !voice_is_triggered(voice)) continue;

            // voice->computing = voice->chord_index == 0;
            voice->flags = (voice->flags & ~VOICE_FLAG_COMPUTING) |
                           (voice->chord_index == 0 ? VOICE_FLAG_COMPUTING : 0);
        }
        break;

    case BBXS_CHORD_TYPE_STRUM:
        for (int i = 0; i < BBXS_SYNTH_MAX_VOICES; ++i) {
            inst_base_voice_s *voice =
                GET_VOICE(params->voice_list, params->sizeof_voice, i);
            if (!voice_is_active(voice) || !voice_is_triggered(voice)) continue;

            if (!voice_is_computing(voice)) {
                if (voice->time_ticks++ >=
                    voice->chord_index * TICKS_PER_PART) {
                    voice->flags |= VOICE_FLAG_COMPUTING;
                    voice->time_ticks = 0;
                }
            }
        }
        break;

    case BBXS_CHORD_TYPE_SIMULTANEOUS:
        for (int i = 0; i < BBXS_SYNTH_MAX_VOICES; ++i) {
            inst_base_voice_s *voice =
                GET_VOICE(params->voice_list, params->sizeof_voice, i);
            if (!voice_is_active(voice) || !voice_is_triggered(voice)) continue;
            voice->flags |= VOICE_FLAG_COMPUTING;
        }
        break;
    }

    const double fade_in = inst->fade_in;
    const double fade_out = inst->fade_out;
    const double note_size = run_ctx->note_size;
    const double mod_x = inst->mod_x;
    const double mod_y = inst->mod_y;
    const double mod_w = inst->mod_wheel;

    for (int i = 0; i < BBXS_SYNTH_MAX_VOICES; i++) {
        inst_base_voice_s *voice =
            GET_VOICE(params->voice_list, params->sizeof_voice, i);

        if (!voice_is_triggered(voice)) continue;

        // FINISH HIM!!!
        if (voice->flags & VOICE_FLAG_IS_ON_LAST_TICK) {
            if (inst->callbacks.voice_end) inst->callbacks.voice_end(inst, i);

            voice->flags = 0;
            continue;
        }

        if (voice_is_computing(voice)) {
            double voice_note_size;
            if (voice->flags & VOICE_FLAG_USE_NOTE_SIZE)
                voice_note_size = note_size;
            else
                voice_note_size = voice->note_size;

            voice_compute_s compute_data = {
                .constants = {.inst = inst,

                              .samples_per_tick = samples_per_tick,
                              .sample_rate = sample_rate,
                              .fade_in = fade_in,
                              .fade_out = fade_out,
                              .cur_beat = beat,
                              .vibrato_params = &vibrato,

                              .note_size = voice_note_size,
                              .mod_x = mod_x,
                              .mod_y = mod_y,
                              .mod_w = mod_w}};

            compute_voice_pre(voice, &compute_data);
            params->compute_voice(inst, voice, &compute_data);
            compute_voice_post(voice, &compute_data);
        }
    }

    inst->last_note_filter = inst->note_filter;
    inst->last_active_chord_id = inst->active_chord_id;

    // update arpeggio time
    inst->arp_time += bbxs__inst_calc_arp_speed(inst->arpeggio_speed);
}

double bbxs__inst_calc_arp_speed(double speed_setting) {
    // uses linear interpolation between array elements for non-integer values
    speed_setting =
        clampd(speed_setting, 0.0, ARPEGGIO_SPEED_SETTING_COUNT - 1);

    double arpeggio_speed = arpeggio_speed_scale[(int)floor(speed_setting)];
    arpeggio_speed =
        fmod(speed_setting, 1.0) *
            (arpeggio_speed_scale[(int)floor(speed_setting + 1.0)] -
             arpeggio_speed) +
        arpeggio_speed;
    return arpeggio_speed;
}

////////////
//  DATA  //
////////////

static const arpeggio_pattern_s arpeggio_patterns[ARPEGGIO_PATTERN_COUNT] = {
    {.length = 1, .pitches = {0}},
    {.length = 2, .pitches = {0, 1}}, // this is the fast version
    {.length = 4, .pitches = {0, 1, 2, 1}},
    {.length = 4, .pitches = {0, 1, 2, 3}},
    {.length = 5, .pitches = {0, 1, 2, 3, 4}},
    {.length = 6, .pitches = {0, 1, 2, 3, 4, 5}},
    {.length = 7, .pitches = {0, 1, 2, 3, 4, 5, 6}},
    {.length = 8, .pitches = {0, 1, 2, 3, 4, 5, 6, 7}},
};

static const arpeggio_pattern_s normal_two_note_arpeggio = {
    .length = 4, .pitches = {0, 0, 1, 1}};

static const char *transition_type_values[] = {"normal", "interrupt",
                                               "continue", "slide"};
static const char *chord_type_values[] = {"simultaneous", "strum", "arpeggio",
                                          "custom interval"};
static const char *vibrato_preset_values[] = {"none",  "light", "delayed",
                                              "heavy", "shaky", "custom"};
static const char *vibrato_values[] = {"normal", "shaky"};
static const char *arpeggio_speed_values[ARPEGGIO_SPEED_SETTING_COUNT] = {
    "x0",      "x0.0625", "x0.125", "x0.2",  "x0.25", "x0.3333", "x0.4", "x0.5",
    "x0.6666", "x0.75",   "x0.8",   "x0.9",  "x1",    "x1.1",    "x1.2", "x1.3",
    "x1.4",    "x1.5",    "x1.6",   "x1.7",  "x1.8",  "x1.9",    "x2",   "x2.1",
    "x2.2",    "x2.3",    "x2.4",   "x2.5",  "x2.6",  "x2.7",    "x2.8", "x2.9",
    "x3",      "x3.1",    "x3.2",   "x3.3",  "x3.4",  "x3.5",    "x3.6", "x3.7",
    "x3.8",    "x3.9",    "x4",     "x4.15", "x4.3",  "x4.5",    "x4.8", "x5",
    "x5.5",    "x6",      "x8"};

#define FILTER_MAX_FREQ BBXS_FILTER_FREQ_MAX
#define FILTER_MAX_GAIN BBXS_FILTER_GAIN_MAX

const unison_desc_s bbxs__unison_info[BBXS_UNISON_COUNT] = {
    // none
    {.voices = 1, .spread = 0.0, .offset = 0.0, .expression = 1.4, .sign = 1.0},
    // shimmer
    {.voices = 2,
     .spread = 0.018,
     .offset = 0.0,
     .expression = 0.8,
     .sign = 1.0},
    // hum
    {.voices = 2,
     .spread = 0.045,
     .offset = 0.0,
     .expression = 1.0,
     .sign = 1.0},
    // honky tonk
    {.voices = 2,
     .spread = 0.09,
     .offset = 0.0,
     .expression = 1.0,
     .sign = 1.0},
    // dissonant
    {.voices = 2,
     .spread = 0.25,
     .offset = 0.0,
     .expression = 0.9,
     .sign = 1.0},
    // fifth
    {.voices = 2, .spread = 3.5, .offset = 3.5, .expression = 0.9, .sign = 1.0},
    // octave
    {.voices = 2, .spread = 6.0, .offset = 6.0, .expression = 0.8, .sign = 1.0},
    // bowed
    {.voices = 2,
     .spread = 0.02,
     .offset = 0.0,
     .expression = 1.0,
     .sign = -1.0},
    // piano
    {.voices = 2,
     .spread = 0.01,
     .offset = 0.0,
     .expression = 1.0,
     .sign = 0.7},
    // warbled
    {.voices = 2,
     .spread = 0.25,
     .offset = 0.05,
     .expression = 0.9,
     .sign = -0.8},
};

bbxs_param_info_s bbxs__base_param_info[BBXS_BASE_PARAM_COUNT] = {
    // general
    {.id = "inFadeIn",
     .name = "Fade In",
     .group = "General",

     .type = BBXS_PARAM_DOUBLE,
     .min_value = 0.0,
     .max_value = 9.0,
     .default_value = 0.0},
    {.id = "inFadeOu",
     .name = "Fade Out",
     .group = "General",

     .type = BBXS_PARAM_DOUBLE,
     .min_value = FADE_OUT_MIN,
     .max_value = FADE_OUT_MAX,
     .default_value = 0.0},

    // modulation params
    {.id = "inModulX",
     .name = "Modulation X",
     .group = "Modulation",

     .type = BBXS_PARAM_DOUBLE,
     .min_value = 0.0,
     .max_value = 1.0,
     .default_value = 0.0},
    {.id = "inModulY",
     .name = "Modulation Y",
     .group = "Modulation",

     .type = BBXS_PARAM_DOUBLE,
     .min_value = 0.0,
     .max_value = 1.0,
     .default_value = 0.0},

    // transition type
    {.id = "inTrnsTg",
     .name = "Transition Type Toggle",
     .group = "Effects/Transition Type",
     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

     .type = BBXS_PARAM_UINT8,
     .min_value = 0,
     .max_value = 1,
     .default_value = 0,
     .enum_values = bbxs__bool_enum_values},
    {.id = "inTrnsTy",
     .name = "Transition Type",
     .group = "Effects/Transition Type",
     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

     .type = BBXS_PARAM_UINT8,
     .min_value = 0,
     .max_value = 3,
     .default_value = 0,
     .enum_values = transition_type_values},

    // chord type
    {.id = "inChdTog",
     .name = "Chord Type Toggle",
     .group = "Effects/Chord Type",
     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

     .type = BBXS_PARAM_UINT8,
     .min_value = 0,
     .max_value = 1,
     .default_value = 0,
     .enum_values = bbxs__bool_enum_values},
    {.id = "inChdTyp",
     .name = "Chord Type",
     .group = "Effects/Chord Type",
     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

     .type = BBXS_PARAM_UINT8,
     .min_value = 0,
     .max_value = 3,
     .default_value = 0,
     .enum_values = chord_type_values},
    {.id = "inArpSpd",
     .name = "Arpeggio Speed",
     .group = "Effects/Chord Type",

     .type = BBXS_PARAM_DOUBLE,
     .min_value = 0,
     .max_value = ARPEGGIO_SPEED_SETTING_COUNT - 1,
     .default_value = 12, // 1.0x speed,

     .enum_values = arpeggio_speed_values},
    {.id = "in2NtMde",
     .name = "Fast Two-Note Arpeggio",
     .group = "Effects/Chord Type",

     .type = BBXS_PARAM_UINT8,
     .min_value = 0,
     .max_value = 1,
     .default_value = 0,

     .enum_values = bbxs__bool_enum_values},
    {.id = "inStrmSp",
     .name = "Strum Speed",
     .group = "Effects/Chord Type",

     .type = BBXS_PARAM_DOUBLE,
     .min_value = 0,
     .max_value = 10,
     .default_value = 1.0},

    // pitch shift
    {.id = "inPtSfTg",
     .name = "Pitch Shift Toggle",
     .group = "Effects/Pitch Shift",
     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

     .type = BBXS_PARAM_UINT8,
     .min_value = 0,
     .max_value = 1,
     .default_value = 0,
     .enum_values = bbxs__bool_enum_values},
    {
        .id = "inPtSfVl",
        .name = "Pitch Shift (st)",
        .group = "Effects/Pitch Shift",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = -12,
        .max_value = 12,
        .default_value = 0,
    },

    // detune
    {.id = "inCntsTg",
     .name = "Detune Toggle",
     .group = "Effects/Detune",
     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

     .type = BBXS_PARAM_UINT8,
     .min_value = 0,
     .max_value = 1,
     .default_value = 0,
     .enum_values = bbxs__bool_enum_values},
    {
        .id = "inCntsVl",
        .name = "Detune (c)",
        .group = "Effects/Detune",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = -200,
        .max_value = 200,
        .default_value = 0,
    },

    // vibrato
    {.id = "inVibTog",
     .name = "Vibrato Toggle",
     .group = "Effects/Vibrato",
     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

     .type = BBXS_PARAM_UINT8,
     .min_value = 0,
     .max_value = 1,
     .default_value = 0,
     .enum_values = bbxs__bool_enum_values},
    {.id = "inVibPrs",
     .name = "Vibrato Preset",
     .group = "Effects/Vibrato",
     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

     .type = BBXS_PARAM_UINT8,
     .min_value = 0,
     .max_value = 5,
     .default_value = 0,
     .enum_values = vibrato_preset_values},
    {.id = "inVibAmp",
     .name = "Vibrato Depth",
     .group = "Effects/Vibrato",

     // in beepbox code, this was quantized to increments of 0.04
     .type = BBXS_PARAM_DOUBLE,
     .min_value = 0,
     .max_value = 2,
     .default_value = 0,
     .enum_values = bbxs__bool_enum_values},
    {
        .id = "inVibSpd",
        .name = "Vibrato Speed",
        .group = "Effects/Vibrato",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = 3.0,
        .default_value = 1.0,
    },
    {
        .id = "inVibDly",
        .name = "Vibrato Delay",
        .group = "Effects/Vibrato",

        .type = BBXS_PARAM_INT,
        .min_value = 0,
        .max_value = 50,
        .default_value = 0,
    },
    {.id = "inVibTyp",
     .name = "Vibrato Type",
     .group = "Effects/Vibrato",
     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

     .type = BBXS_PARAM_UINT8,
     .min_value = 0,
     .max_value = 1,
     .default_value = 0,
     .enum_values = vibrato_values},

    // note filter
    /*
    local template = [[{
        .id = "inFlTp@",
        .name = "Note Filter # Type",
        .group = "Effects/Note Filter",
        .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

        .type = BBXS_PARAM_UINT8,
        .min_value = 0,
        .max_value = 3,
        .enum_values = filt_type_enum,
    },
    {
        .id = "inFlHz@",
        .name = "Note Filter # Freq.",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_FREQ,
    },
    {
        .id = "inFlDb@",
        .name = "Note Filter # Gain",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_GAIN,
    },
    ]]

    local build = {}
    for i=1, 8 do
        local repl = template:gsub("#", tostring(i)):gsub("@",
    string.format("%02i", i)) table.insert(build, repl) end

    local str = table.concat(build)

    local p = assert(io.popen("clip.exe", "w"))
    p:write(str)
    p:close()
    */
    {
        .id = "inNFlTog",
        .name = "Note Filter Toggle",
        .group = "Effects/Note Filter",
        .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

        .type = BBXS_PARAM_UINT8,
        .min_value = 0,
        .max_value = 1,
        .enum_values = bbxs__bool_enum_values,
    },
    {
        .id = "inFlTp01",
        .name = "Note Filter 1 Type",
        .group = "Effects/Note Filter",
        .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

        .type = BBXS_PARAM_UINT8,
        .min_value = 0,
        .max_value = 3,
        .enum_values = bbxs__filter_type_enum_values,
    },
    {
        .id = "inFlHz01",
        .name = "Note Filter 1 Freq.",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_FREQ,
    },
    {
        .id = "inFlDb01",
        .name = "Note Filter 1 Gain",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_GAIN,
    },
    {
        .id = "inFlTp02",
        .name = "Note Filter 2 Type",
        .group = "Effects/Note Filter",
        .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

        .type = BBXS_PARAM_UINT8,
        .min_value = 0,
        .max_value = 3,
        .enum_values = bbxs__filter_type_enum_values,
    },
    {
        .id = "inFlHz02",
        .name = "Note Filter 2 Freq.",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_FREQ,
    },
    {
        .id = "inFlDb02",
        .name = "Note Filter 2 Gain",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_GAIN,
    },
    {
        .id = "inFlTp03",
        .name = "Note Filter 3 Type",
        .group = "Effects/Note Filter",
        .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

        .type = BBXS_PARAM_UINT8,
        .min_value = 0,
        .max_value = 3,
        .enum_values = bbxs__filter_type_enum_values,
    },
    {
        .id = "inFlHz03",
        .name = "Note Filter 3 Freq.",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_FREQ,
    },
    {
        .id = "inFlDb03",
        .name = "Note Filter 3 Gain",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_GAIN,
    },
    {
        .id = "inFlTp04",
        .name = "Note Filter 4 Type",
        .group = "Effects/Note Filter",
        .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

        .type = BBXS_PARAM_UINT8,
        .min_value = 0,
        .max_value = 3,
        .enum_values = bbxs__filter_type_enum_values,
    },
    {
        .id = "inFlHz04",
        .name = "Note Filter 4 Freq.",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_FREQ,
    },
    {
        .id = "inFlDb04",
        .name = "Note Filter 4 Gain",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_GAIN,
    },
    {
        .id = "inFlTp05",
        .name = "Note Filter 5 Type",
        .group = "Effects/Note Filter",
        .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

        .type = BBXS_PARAM_UINT8,
        .min_value = 0,
        .max_value = 3,
        .enum_values = bbxs__filter_type_enum_values,
    },
    {
        .id = "inFlHz05",
        .name = "Note Filter 5 Freq.",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_FREQ,
    },
    {
        .id = "inFlDb05",
        .name = "Note Filter 5 Gain",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_GAIN,
    },
    {
        .id = "inFlTp06",
        .name = "Note Filter 6 Type",
        .group = "Effects/Note Filter",
        .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

        .type = BBXS_PARAM_UINT8,
        .min_value = 0,
        .max_value = 3,
        .enum_values = bbxs__filter_type_enum_values,
    },
    {
        .id = "inFlHz06",
        .name = "Note Filter 6 Freq.",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_FREQ,
    },
    {
        .id = "inFlDb06",
        .name = "Note Filter 6 Gain",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_GAIN,
    },
    {
        .id = "inFlTp07",
        .name = "Note Filter 7 Type",
        .group = "Effects/Note Filter",
        .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

        .type = BBXS_PARAM_UINT8,
        .min_value = 0,
        .max_value = 3,
        .enum_values = bbxs__filter_type_enum_values,
    },
    {
        .id = "inFlHz07",
        .name = "Note Filter 7 Freq.",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_FREQ,
    },
    {
        .id = "inFlDb07",
        .name = "Note Filter 7 Gain",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_GAIN,
    },
    {
        .id = "inFlTp08",
        .name = "Note Filter 8 Type",
        .group = "Effects/Note Filter",
        .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

        .type = BBXS_PARAM_UINT8,
        .min_value = 0,
        .max_value = 3,
        .enum_values = bbxs__filter_type_enum_values,
    },
    {
        .id = "inFlHz08",
        .name = "Note Filter 8 Freq.",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_FREQ,
    },
    {
        .id = "inFlDb08",
        .name = "Note Filter 8 Gain",
        .group = "Effects/Note Filter",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_GAIN,
    },

    // eq filter
    /*
    local template = [[{
        .name = "EQ # Type",
        .group = "EQ",
        .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

        .type = BBXS_PARAM_UINT8,
        .min_value = 0,
        .max_value = 3,
        .enum_values = filt_type_enum,
    },
    {
        .name = "EQ # Freq.",
        .group = "EQ",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_FREQ,
    },
    {
        .name = "EQ # Gain",
        .group = "EQ",

        .type = BBXS_PARAM_DOUBLE,
        .min_value = 0,
        .max_value = FILTER_MAX_GAIN,
    },
    ]]

    local build = {}
    for i=1, 8 do
        local repl = template:gsub("#", tostring(i))
        table.insert(build, repl)
    end

    local str = table.concat(build)

    local p = assert(io.popen("clip.exe", "w"))
    p:write(str)
    p:close()
    */
    // {
    //     .name = "EQ 1 Type",
    //     .group = "EQ",
    //     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

    //     .type = BBXS_PARAM_UINT8,
    //     .min_value = 0,
    //     .max_value = 3,
    //     .enum_values = filt_type_enum,
    // },
    // {
    //     .name = "EQ 1 Freq.",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_FREQ,
    // },
    // {
    //     .name = "EQ 1 Gain",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_GAIN,
    // },
    // {
    //     .name = "EQ 2 Type",
    //     .group = "EQ",
    //     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

    //     .type = BBXS_PARAM_UINT8,
    //     .min_value = 0,
    //     .max_value = 3,
    //     .enum_values = filt_type_enum,
    // },
    // {
    //     .name = "EQ 2 Freq.",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_FREQ,
    // },
    // {
    //     .name = "EQ 2 Gain",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_GAIN,
    // },
    // {
    //     .name = "EQ 3 Type",
    //     .group = "EQ",
    //     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

    //     .type = BBXS_PARAM_UINT8,
    //     .min_value = 0,
    //     .max_value = 3,
    //     .enum_values = filt_type_enum,
    // },
    // {
    //     .name = "EQ 3 Freq.",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_FREQ,
    // },
    // {
    //     .name = "EQ 3 Gain",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_GAIN,
    // },
    // {
    //     .name = "EQ 4 Type",
    //     .group = "EQ",
    //     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

    //     .type = BBXS_PARAM_UINT8,
    //     .min_value = 0,
    //     .max_value = 3,
    //     .enum_values = filt_type_enum,
    // },
    // {
    //     .name = "EQ 4 Freq.",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_FREQ,
    // },
    // {
    //     .name = "EQ 4 Gain",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_GAIN,
    // },
    // {
    //     .name = "EQ 5 Type",
    //     .group = "EQ",
    //     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

    //     .type = BBXS_PARAM_UINT8,
    //     .min_value = 0,
    //     .max_value = 3,
    //     .enum_values = filt_type_enum,
    // },
    // {
    //     .name = "EQ 5 Freq.",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_FREQ,
    // },
    // {
    //     .name = "EQ 5 Gain",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_GAIN,
    // },
    // {
    //     .name = "EQ 6 Type",
    //     .group = "EQ",
    //     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

    //     .type = BBXS_PARAM_UINT8,
    //     .min_value = 0,
    //     .max_value = 3,
    //     .enum_values = filt_type_enum,
    // },
    // {
    //     .name = "EQ 6 Freq.",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_FREQ,
    // },
    // {
    //     .name = "EQ 6 Gain",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_GAIN,
    // },
    // {
    //     .name = "EQ 7 Type",
    //     .group = "EQ",
    //     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

    //     .type = BBXS_PARAM_UINT8,
    //     .min_value = 0,
    //     .max_value = 3,
    //     .enum_values = filt_type_enum,
    // },
    // {
    //     .name = "EQ 7 Freq.",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_FREQ,
    // },
    // {
    //     .name = "EQ 7 Gain",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_GAIN,
    // },
    // {
    //     .name = "EQ 8 Type",
    //     .group = "EQ",
    //     .flags = BBXS_PARAM_FLAG_NO_AUTOMATION,

    //     .type = BBXS_PARAM_UINT8,
    //     .min_value = 0,
    //     .max_value = 3,
    //     .enum_values = filt_type_enum,
    // },
    // {
    //     .name = "EQ 8 Freq.",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_FREQ,
    // },
    // {
    //     .name = "EQ 8 Gain",
    //     .group = "EQ",

    //     .type = BBXS_PARAM_DOUBLE,
    //     .min_value = 0,
    //     .max_value = FILTER_MAX_GAIN,
    // },
};

size_t bbxs__base_param_offsets[BBXS_BASE_PARAM_COUNT] = {
    // general
    offsetof(bbxs_synth_s, fade_in),
    offsetof(bbxs_synth_s, fade_out),

    // modulation
    offsetof(bbxs_synth_s, mod_x),
    offsetof(bbxs_synth_s, mod_y),

    // transition type
    offsetof(bbxs_synth_s, active_effects[BBXS_SYNTHFX_TRANSITION_TYPE]),
    offsetof(bbxs_synth_s, transition_type),

    // chord type
    offsetof(bbxs_synth_s, active_effects[BBXS_SYNTHFX_CHORD_TYPE]),
    offsetof(bbxs_synth_s, chord_type),
    offsetof(bbxs_synth_s, arpeggio_speed),
    offsetof(bbxs_synth_s, fast_two_note_arpeggio),
    offsetof(bbxs_synth_s, strum_speed),

    // pitch shift
    offsetof(bbxs_synth_s, active_effects[BBXS_SYNTHFX_PITCH_SHIFT]),
    offsetof(bbxs_synth_s, pitch_shift),

    // detune
    offsetof(bbxs_synth_s, active_effects[BBXS_SYNTHFX_DETUNE]),
    offsetof(bbxs_synth_s, detune),

    // vibrato
    offsetof(bbxs_synth_s, active_effects[BBXS_SYNTHFX_VIBRATO]),
    offsetof(bbxs_synth_s, vibrato_preset),
    offsetof(bbxs_synth_s, vibrato.depth),
    offsetof(bbxs_synth_s, vibrato.speed),
    offsetof(bbxs_synth_s, vibrato.delay),
    offsetof(bbxs_synth_s, vibrato.type),

    // note filter params
    offsetof(bbxs_synth_s, active_effects[BBXS_SYNTHFX_NOTE_FILTER]),
    offsetof(bbxs_synth_s, note_filter.type[0]),
    offsetof(bbxs_synth_s, note_filter.freq_idx[0]),
    offsetof(bbxs_synth_s, note_filter.gain_idx[0]),
    offsetof(bbxs_synth_s, note_filter.type[1]),
    offsetof(bbxs_synth_s, note_filter.freq_idx[1]),
    offsetof(bbxs_synth_s, note_filter.gain_idx[1]),
    offsetof(bbxs_synth_s, note_filter.type[2]),
    offsetof(bbxs_synth_s, note_filter.freq_idx[2]),
    offsetof(bbxs_synth_s, note_filter.gain_idx[2]),
    offsetof(bbxs_synth_s, note_filter.type[3]),
    offsetof(bbxs_synth_s, note_filter.freq_idx[3]),
    offsetof(bbxs_synth_s, note_filter.gain_idx[3]),
    offsetof(bbxs_synth_s, note_filter.type[4]),
    offsetof(bbxs_synth_s, note_filter.freq_idx[4]),
    offsetof(bbxs_synth_s, note_filter.gain_idx[4]),
    offsetof(bbxs_synth_s, note_filter.type[5]),
    offsetof(bbxs_synth_s, note_filter.freq_idx[5]),
    offsetof(bbxs_synth_s, note_filter.gain_idx[5]),
    offsetof(bbxs_synth_s, note_filter.type[6]),
    offsetof(bbxs_synth_s, note_filter.freq_idx[6]),
    offsetof(bbxs_synth_s, note_filter.gain_idx[6]),
    offsetof(bbxs_synth_s, note_filter.type[7]),
    offsetof(bbxs_synth_s, note_filter.freq_idx[7]),
    offsetof(bbxs_synth_s, note_filter.gain_idx[7]),
};