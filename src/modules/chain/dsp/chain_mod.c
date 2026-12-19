/*
 * Signal Chain — runtime modulation bus (non-destructive overlay).
 * Split from chain_host.c (2026-06 cleanup step 10); pure relocation,
 * no behavior change. Shared types/decls live in chain_internal.h.
 */

#include "chain_internal.h"

static float chain_mod_clampf(float value, float min_val, float max_val) {
    if (value < min_val) return min_val;
    if (value > max_val) return max_val;
    return value;
}

static int chain_mod_get_param_string(chain_instance_t *inst,
                                      const char *target,
                                      const char *param,
                                      char *buf,
                                      int buf_len) {
    if (!inst || !target || !param || !buf || buf_len < 2) return -1;

    if (strcmp(target, "synth") == 0) {
        if (inst->synth_plugin_v2 && inst->synth_instance && inst->synth_plugin_v2->get_param) {
            return inst->synth_plugin_v2->get_param(inst->synth_instance, param, buf, buf_len);
        }
        return -1;
    }

    if (strncmp(target, "fx", 2) == 0) {
        int fx_slot = atoi(target + 2) - 1;
        if (fx_slot < 0 || fx_slot >= MAX_AUDIO_FX || fx_slot >= inst->fx_count) return -1;

        if (inst->fx_is_v2[fx_slot] && inst->fx_plugins_v2[fx_slot] && inst->fx_instances[fx_slot]) {
            return inst->fx_plugins_v2[fx_slot]->get_param(inst->fx_instances[fx_slot], param, buf, buf_len);
        }
        return -1;
    }

    if (strncmp(target, "midi_fx", 7) == 0) {
        int midi_fx_slot = 0;
        if (target[7] != '\0') {
            midi_fx_slot = atoi(target + 7) - 1;
        }
        if (midi_fx_slot < 0 || midi_fx_slot >= MAX_MIDI_FX || midi_fx_slot >= inst->midi_fx_count) return -1;
        if (inst->midi_fx_plugins[midi_fx_slot] && inst->midi_fx_instances[midi_fx_slot]) {
            return inst->midi_fx_plugins[midi_fx_slot]->get_param(inst->midi_fx_instances[midi_fx_slot],
                                                                  param,
                                                                  buf,
                                                                  buf_len);
        }
        return -1;
    }

    return -1;
}

static int chain_mod_set_param_string(chain_instance_t *inst,
                                      const char *target,
                                      const char *param,
                                      const char *val) {
    if (!inst || !target || !param || !val) return -1;

    if (strcmp(target, "synth") == 0) {
        if (inst->synth_plugin_v2 && inst->synth_instance && inst->synth_plugin_v2->set_param) {
            inst->synth_plugin_v2->set_param(inst->synth_instance, param, val);
            return 0;
        }
        return -1;
    }

    if (strncmp(target, "fx", 2) == 0) {
        int fx_slot = atoi(target + 2) - 1;
        if (fx_slot < 0 || fx_slot >= MAX_AUDIO_FX || fx_slot >= inst->fx_count) return -1;

        if (inst->fx_is_v2[fx_slot] && inst->fx_plugins_v2[fx_slot] && inst->fx_instances[fx_slot]) {
            inst->fx_plugins_v2[fx_slot]->set_param(inst->fx_instances[fx_slot], param, val);
            return 0;
        }
        return -1;
    }

    if (strncmp(target, "midi_fx", 7) == 0) {
        int midi_fx_slot = 0;
        if (target[7] != '\0') {
            midi_fx_slot = atoi(target + 7) - 1;
        }
        if (midi_fx_slot < 0 || midi_fx_slot >= MAX_MIDI_FX || midi_fx_slot >= inst->midi_fx_count) return -1;
        if (inst->midi_fx_plugins[midi_fx_slot] && inst->midi_fx_instances[midi_fx_slot]) {
            inst->midi_fx_plugins[midi_fx_slot]->set_param(inst->midi_fx_instances[midi_fx_slot], param, val);
            return 0;
        }
        return -1;
    }

    return -1;
}

static int chain_mod_has_active_sources(const mod_target_state_t *entry) {
    if (!entry) return 0;

    for (int i = 0; i < MAX_MOD_SOURCES_PER_TARGET; i++) {
        if (entry->sources[i].active) return 1;
    }
    return 0;
}

static float chain_mod_sum_contributions(const mod_target_state_t *entry) {
    float sum = 0.0f;
    if (!entry) return sum;

    for (int i = 0; i < MAX_MOD_SOURCES_PER_TARGET; i++) {
        if (!entry->sources[i].active) continue;
        sum += entry->sources[i].contribution;
    }
    return sum;
}

static mod_source_contribution_t *chain_mod_find_source_contribution(mod_target_state_t *entry,
                                                                     const char *source_id) {
    if (!entry || !source_id || !source_id[0]) return NULL;

    for (int i = 0; i < MAX_MOD_SOURCES_PER_TARGET; i++) {
        mod_source_contribution_t *source_entry = &entry->sources[i];
        if (!source_entry->active) continue;
        if (strcmp(source_entry->source_id, source_id) == 0) return source_entry;
    }

    return NULL;
}

static mod_source_contribution_t *chain_mod_find_or_alloc_source_contribution(mod_target_state_t *entry,
                                                                               const char *source_id) {
    if (!entry || !source_id || !source_id[0]) return NULL;
    /* Never truncate: a stored prefix fails every later strcmp against the
     * full id. The emitters refuse (and count) before reaching here; this is
     * the backstop for any caller that does not. */
    if (strnlen(source_id, MOD_SOURCE_ID_LEN) >= MOD_SOURCE_ID_LEN) return NULL;

    mod_source_contribution_t *source_entry = chain_mod_find_source_contribution(entry, source_id);
    if (source_entry) return source_entry;

    for (int i = 0; i < MAX_MOD_SOURCES_PER_TARGET; i++) {
        source_entry = &entry->sources[i];
        if (source_entry->active) continue;
        memset(source_entry, 0, sizeof(*source_entry));
        source_entry->active = 1;
        memcpy(source_entry->source_id, source_id, strlen(source_id) + 1);
        return source_entry;
    }

    return NULL;
}

static void chain_mod_remove_source_contribution(mod_target_state_t *entry, const char *source_id) {
    mod_source_contribution_t *source_entry = chain_mod_find_source_contribution(entry, source_id);
    if (!source_entry) return;
    memset(source_entry, 0, sizeof(*source_entry));
}

static void chain_mod_recompute_effective(mod_target_state_t *entry) {
    if (!entry) return;

    /* An override REPLACES the base rather than adding to it -- a lane is
     * absolute, not an offset. Every other active source still SUMS, on top
     * of whichever base this loop lands on, so an LFO composes with a lane
     * exactly as it composes with the knob. At most one override is expected
     * per target; a second one simply overwrites `base` again in slot order,
     * same as two `set_param`s would. */
    /*
     * THREE LAYERS, IN A FIXED ORDER -- never slot order:
     *   1. the knob (base_value), REPLACED by an automation lane's override;
     *   2. a SCENE morph resolved against that result, so the unlocked end of
     *      a morph is whatever the automation is playing -- a scene holds a
     *      value where it locks one and hands back to the lane where it does
     *      not;
     *   3. offsets (LFOs) summed on top.
     * Resolving in slot order made "lane vs scene" depend on which source
     * happened to allocate first.
     */
    float base = entry->base_value;
    float sum = 0.0f;
    const mod_source_contribution_t *morph = NULL;
    for (int i = 0; i < MAX_MOD_SOURCES_PER_TARGET; i++) {
        const mod_source_contribution_t *s = &entry->sources[i];
        if (!s->active) continue;
        if (s->is_morph) morph = s;
        else if (s->is_override) base = s->contribution;
        else sum += s->contribution;
    }
    if (morph) {
        int kind = entry->type == KNOB_TYPE_ENUM ? SCENE_KIND_ENUM
                 : entry->type == KNOB_TYPE_INT  ? SCENE_KIND_INT : SCENE_KIND_FLOAT;
        if (morph->takeover.on) {
            const float va = morph->morph_has_a ? morph->morph_a : base;
            const float vb = morph->morph_has_b ? morph->morph_b : base;
            base = scene_takeover_value(&morph->takeover, va, vb, morph->morph_x, kind);
        } else {
            base = scene_morph_value(morph->morph_has_a, morph->morph_a,
                                     morph->morph_has_b, morph->morph_b,
                                     base, morph->morph_x, kind);
        }
    }

    float effective = chain_mod_clampf(base + sum, entry->min_val, entry->max_val);
    if (entry->type == KNOB_TYPE_INT || entry->type == KNOB_TYPE_ENUM) {
        effective = (float)((int)effective);
    }
    entry->effective_value = chain_mod_clampf(effective, entry->min_val, entry->max_val);
}

mod_target_state_t *chain_mod_find_target_entry(chain_instance_t *inst,
                                                        const char *target,
                                                        const char *param) {
    if (!inst || !target || !param) return NULL;

    for (int i = 0; i < inst->mod_target_count && i < MAX_MOD_TARGETS; i++) {
        mod_target_state_t *entry = &inst->mod_targets[i];
        if (!entry->active) continue;
        if (strcmp(entry->target, target) == 0 && strcmp(entry->param, param) == 0) {
            return entry;
        }
    }
    return NULL;
}

static mod_target_state_t *chain_mod_alloc_target_entry(chain_instance_t *inst,
                                                         const char *target,
                                                         const char *param) {
    mod_target_state_t *entry = chain_mod_find_target_entry(inst, target, param);
    if (entry) return entry;
    if (!inst || !target || !param) return NULL;

    for (int i = 0; i < MAX_MOD_TARGETS; i++) {
        entry = &inst->mod_targets[i];
        if (entry->active) continue;

        memset(entry, 0, sizeof(*entry));
        entry->active = 1;
        strncpy(entry->target, target, sizeof(entry->target) - 1);
        strncpy(entry->param, param, sizeof(entry->param) - 1);
        entry->min_val = 0.0f;
        entry->max_val = 1.0f;
        entry->type = KNOB_TYPE_FLOAT;

        if (i >= inst->mod_target_count) {
            inst->mod_target_count = i + 1;
        }
        return entry;
    }

    return NULL;
}

int chain_mod_is_target_active(chain_instance_t *inst, const char *target, const char *param) {
    mod_target_state_t *entry = chain_mod_find_target_entry(inst, target, param);
    return (entry && entry->active && entry->enabled);
}

void chain_mod_update_base_from_set_param(chain_instance_t *inst,
                                                 const char *target,
                                                 const char *param,
                                                 const char *val) {
    if (!inst || !target || !param || !val) return;

    mod_target_state_t *entry = chain_mod_find_target_entry(inst, target, param);
    if (!entry || !entry->active) return;

    chain_param_info_t *pinfo = find_param_by_key(inst, target, param);
    if (pinfo) {
        entry->type = pinfo->type;
        entry->min_val = pinfo->min_val;
        entry->max_val = pinfo->max_val;
    }

    float base = entry->base_value;
    if (pinfo) {
        base = dsp_value_to_float(val, pinfo, base);
    } else {
        char *endptr = NULL;
        float parsed = strtof(val, &endptr);
        if (endptr != val) {
            base = parsed;
        }
    }

    entry->base_value = chain_mod_clampf(base, entry->min_val, entry->max_val);
}

void chain_mod_apply_effective_value(chain_instance_t *inst, mod_target_state_t *entry, int force_write) {
    if (!inst || !entry || !entry->active) return;

    chain_mod_recompute_effective(entry);

    uint64_t now_ms = 0;
    uint32_t min_interval_ms = 0;
    if (entry->type == KNOB_TYPE_INT || entry->type == KNOB_TYPE_ENUM) {
        min_interval_ms = MOD_INT_ENUM_MIN_INTERVAL_MS;
    }

    if (!force_write) {
        if (entry->has_last_applied) {
            if (entry->type == KNOB_TYPE_INT || entry->type == KNOB_TYPE_ENUM) {
                if ((int)entry->effective_value == (int)entry->last_applied_value) {
                    return;
                }
            } else if (fabsf(entry->effective_value - entry->last_applied_value) < MOD_FLOAT_CHANGE_EPSILON) {
                return;
            }
        }

        if (min_interval_ms > 0) {
            now_ms = get_time_ms();
            if (entry->last_applied_ms > 0 && (now_ms - entry->last_applied_ms) < min_interval_ms) {
                return;
            }
        }
    }

    char val_str[32];
    if (entry->type == KNOB_TYPE_INT || entry->type == KNOB_TYPE_ENUM) {
        snprintf(val_str, sizeof(val_str), "%d", (int)entry->effective_value);
    } else {
        snprintf(val_str, sizeof(val_str), "%.6f", entry->effective_value);
    }

    int rc = chain_mod_set_param_string(inst, entry->target, entry->param, val_str);
    if (rc == 0) {
        entry->last_applied_value = entry->effective_value;
        if (now_ms == 0) now_ms = get_time_ms();
        entry->last_applied_ms = now_ms;
        entry->has_last_applied = 1;
    }
}

static void chain_mod_clear_target_entry(chain_instance_t *inst, mod_target_state_t *entry, int restore_base) {
    if (!inst || !entry || !entry->active) return;

    entry->enabled = 0;
    if (restore_base) {
        entry->effective_value = entry->base_value;
        chain_mod_apply_effective_value(inst, entry, 1);
    }
    memset(entry, 0, sizeof(*entry));

    while (inst->mod_target_count > 0 &&
           !inst->mod_targets[inst->mod_target_count - 1].active) {
        inst->mod_target_count--;
    }
}

void chain_mod_clear_target_entries(chain_instance_t *inst, const char *target, int restore_base) {
    if (!inst || !target || !target[0]) return;

    for (int i = 0; i < inst->mod_target_count && i < MAX_MOD_TARGETS; i++) {
        mod_target_state_t *entry = &inst->mod_targets[i];
        if (!entry->active) continue;
        if (strcmp(entry->target, target) != 0) continue;
        chain_mod_clear_target_entry(inst, entry, restore_base);
    }
}

/* Optional getter helper: key suffix ':base' returns non-modulated base value.
 * Example: 'synth:cutoff:base' -> base cutoff while modulation is active. */
int chain_mod_get_base_for_subkey(chain_instance_t *inst,
                                         const char *target,
                                         const char *subkey,
                                         char *buf,
                                         int buf_len) {
    if (!inst || !target || !subkey || !buf || buf_len < 2) return -1;

    const size_t suffix_len = 5; /* ":base" */
    const size_t subkey_len = strlen(subkey);
    if (subkey_len <= suffix_len || strcmp(subkey + subkey_len - suffix_len, ":base") != 0) {
        return -1;
    }

    char param[64];
    const size_t param_len = subkey_len - suffix_len;
    if (param_len == 0 || param_len >= sizeof(param)) return -1;
    memcpy(param, subkey, param_len);
    param[param_len] = '\0';

    mod_target_state_t *entry = chain_mod_find_target_entry(inst, target, param);
    if (entry && entry->active) {
        if (entry->type == KNOB_TYPE_INT || entry->type == KNOB_TYPE_ENUM) {
            return snprintf(buf, buf_len, "%d", (int)entry->base_value);
        }
        return snprintf(buf, buf_len, "%.6f", entry->base_value);
    }

    /* If not modulated, return current plugin value for compatibility. */
    return chain_mod_get_param_string(inst, target, param, buf, buf_len);
}

/* A DEFAULT OF "no lane", so this file can be compiled and linked ON ITS OWN.
 *
 * Three unit tests build chain_mod.c without the lanes TU, and a hard call
 * there is a link error rather than a behaviour change -- the same reason
 * `shim_step_mark_used` is weak on the host side. The strong definition in
 * chain_lanes.c wins wherever the chain is actually built. */
__attribute__((weak)) int lane_automates_param(chain_instance_t *inst,
                                               const char *target,
                                               const char *param) {
    (void)inst; (void)target; (void)param;
    return 0;
}

/* Optional getter helper: key suffix ':modulated' returns whether a target
 * currently has at least one active modulation source. */
int chain_mod_get_modulated_for_subkey(chain_instance_t *inst,
                                              const char *target,
                                              const char *subkey,
                                              char *buf,
                                              int buf_len) {
    if (!inst || !target || !subkey || !buf || buf_len < 2) return -1;

    const size_t suffix_len = 10; /* ":modulated" */
    const size_t subkey_len = strlen(subkey);
    if (subkey_len <= suffix_len || strcmp(subkey + subkey_len - suffix_len, ":modulated") != 0) {
        return -1;
    }

    char param[64];
    const size_t param_len = subkey_len - suffix_len;
    if (param_len == 0 || param_len >= sizeof(param)) return -1;
    memcpy(param, subkey, param_len);
    param[param_len] = '\0';

    mod_target_state_t *entry = chain_mod_find_target_entry(inst, target, param);
    if (entry && entry->active && chain_mod_has_active_sources(entry)) {
        return snprintf(buf, buf_len, "1");
    }
    /* ...or a LANE automates it, even with no override live this instant.
     * A p-lock's override is up for one step per loop and this flag is
     * sampled about once a second, so asking only the live sources answers
     * "not automated" almost every time it is asked -- and the cell then
     * shows the base while the ear hears the lock. See lane_automates_param. */
    if (lane_automates_param(inst, target, param)) {
        return snprintf(buf, buf_len, "1");
    }
    return snprintf(buf, buf_len, "0");
}

/* Plain-key interception: while 'subkey' (no suffix) is an actively modulated
 * target, answer with the BASE value — the number the user set and the number
 * set_param writes (chain_mod_update_base_from_set_param). Without this a
 * plain read falls through to the plugin, which holds the last EFFECTIVE
 * (base+mod) value the overlay wrote into it, so every mod-unaware UI reads
 * back a value the user didn't set and the knob appears dead (#276). Callers
 * that want the driven value ask for ':effective'. Returns -1 when the key is
 * not an actively modulated target, so the caller falls through as before. */
int chain_mod_get_base_for_plain_key(chain_instance_t *inst,
                                     const char *target,
                                     const char *subkey,
                                     char *buf,
                                     int buf_len) {
    if (!inst || !target || !subkey || !buf || buf_len < 2) return -1;

    mod_target_state_t *entry = chain_mod_find_target_entry(inst, target, subkey);
    if (!entry || !entry->active || !chain_mod_has_active_sources(entry)) return -1;

    if (entry->type == KNOB_TYPE_INT || entry->type == KNOB_TYPE_ENUM) {
        return snprintf(buf, buf_len, "%d", (int)entry->base_value);
    }
    return snprintf(buf, buf_len, "%.6f", entry->base_value);
}

/* Optional getter helper: key suffix ':effective' returns the driven
 * (base+mod) value while modulation is active. This is the value the plain
 * key used to leak; the UIs that deliberately display it (the dot on the arc,
 * the wav editor's mod marker) ask for it by name now. */
int chain_mod_get_effective_for_subkey(chain_instance_t *inst,
                                       const char *target,
                                       const char *subkey,
                                       char *buf,
                                       int buf_len) {
    if (!inst || !target || !subkey || !buf || buf_len < 2) return -1;

    const size_t suffix_len = 10; /* ":effective" */
    const size_t subkey_len = strlen(subkey);
    if (subkey_len <= suffix_len || strcmp(subkey + subkey_len - suffix_len, ":effective") != 0) {
        return -1;
    }

    char param[64];
    const size_t param_len = subkey_len - suffix_len;
    if (param_len == 0 || param_len >= sizeof(param)) return -1;
    memcpy(param, subkey, param_len);
    param[param_len] = '\0';

    mod_target_state_t *entry = chain_mod_find_target_entry(inst, target, param);
    if (entry && entry->active) {
        if (entry->type == KNOB_TYPE_INT || entry->type == KNOB_TYPE_ENUM) {
            return snprintf(buf, buf_len, "%d", (int)entry->effective_value);
        }
        return snprintf(buf, buf_len, "%.6f", entry->effective_value);
    }

    /*
     * NOT MODULATED BY THE CHAIN -- BUT THE PLUGIN MAY STILL BE DRIVING IT.
     *
     * This stripped ":effective" and asked for the plain key, which is right
     * only if the chain is the sole thing that can move a parameter. It is not.
     * A synth that drives its own value serves `<key>:effective` itself --
     * MonkSynth sweeps its vowel from pad pressure, exactly as the original
     * swept it from the pitch wheel -- and that answer was thrown away here:
     * the suffix consumed, the plain key asked, the KNOB value returned. Every
     * picture of that vowel sat still while the sound moved.
     *
     * So ask the plugin BY NAME first, and fall back to the plain key only when
     * it does not answer. A module that has never heard of `:effective` misses,
     * and the old behaviour is exactly what remains.
     *
     * "" is a MISS, not a value: an unserved key comes back as an empty buffer,
     * and taking that as an answer would blank the reading on screen.
     */
    char eff_key[96];
    const int n = snprintf(eff_key, sizeof(eff_key), "%s:effective", param);
    if (n > 0 && n < (int)sizeof(eff_key)) {
        const int r = chain_mod_get_param_string(inst, target, eff_key, buf, buf_len);
        if (r > 0 && buf[0] != '\0') return r;
    }

    /* Nothing is driving it: the plugin's current value IS the effective one. */
    return chain_mod_get_param_string(inst, target, param, buf, buf_len);
}

/* DOES THIS SOURCE ID FIT THE BUS? A refusal is COUNTED
 * (inst->mod_source_id_refused) and the emit fails -- never a truncation.
 * Truncating was the defect: the stored prefix never matched the full id
 * again, so each block allocated a new source until all
 * MAX_MOD_SOURCES_PER_TARGET were taken, the parameter froze, and the release
 * could not find its own source, leaving the knob dead until the module was
 * unloaded. Checked BEFORE the target entry is allocated, so a refused id
 * leaves nothing behind. */
static int chain_mod_source_id_fits(chain_instance_t *inst, const char *source_id) {
    if (strnlen(source_id, MOD_SOURCE_ID_LEN) < MOD_SOURCE_ID_LEN) return 1;
    inst->mod_source_id_refused++;
    return 0;
}

/* Runtime modulation callback (initial stateful implementation).
 * Applies non-destructive contribution math and stores effective values. */
int chain_mod_emit_value(void *ctx,
                                const char *source_id,
                                const char *target,
                                const char *param,
                                float signal,
                                float depth,
                                float offset,
                                int bipolar,
                                int enabled) {
    chain_instance_t *inst = (chain_instance_t *)ctx;
    if (!inst || !source_id || !target || !param) return -1;

    if (!enabled) {
        chain_mod_clear_source(inst, source_id);
        return 0;
    }
    if (!chain_mod_source_id_fits(inst, source_id)) return -1;

    chain_param_info_t *pinfo = find_param_by_key(inst, target, param);
    if (!pinfo) {
        mod_target_state_t *stale = chain_mod_find_target_entry(inst, target, param);
        if (stale && stale->active) {
            chain_mod_remove_source_contribution(stale, source_id);
            if (!chain_mod_has_active_sources(stale)) {
                chain_mod_clear_target_entry(inst, stale, 0);
            }
        }
        return -1;
    }
    mod_target_state_t *entry = chain_mod_alloc_target_entry(inst, target, param);
    if (!entry) return -1;

    mod_source_contribution_t *source_entry = chain_mod_find_or_alloc_source_contribution(entry, source_id);
    if (!source_entry) return -1;

    if (!entry->enabled) {
        float base = pinfo->default_val;
        char val_buf[64];
        if (chain_mod_get_param_string(inst, target, param, val_buf, sizeof(val_buf)) > 0) {
            base = dsp_value_to_float(val_buf, pinfo, base);
        }
        entry->base_value = chain_mod_clampf(base, pinfo->min_val, pinfo->max_val);
    }

    entry->type = pinfo->type;
    entry->min_val = pinfo->min_val;
    entry->max_val = pinfo->max_val;

    /* For unipolar sources, map [-1,1] into [0,1] before depth scaling. */
    float mod_signal = signal;
    if (!bipolar) {
        mod_signal = (signal + 1.0f) * 0.5f;
    }

    /* Scale source depth/offset by target parameter range so a depth of 1.0
     * has meaningful effect on large-range params (e.g. 0..127). */
    float range_span = entry->max_val - entry->min_val;
    if (range_span <= 0.0f) {
        range_span = 1.0f;
    }
    float range_scale = bipolar ? (0.5f * range_span) : range_span;
    source_entry->contribution = ((mod_signal * depth) + offset) * range_scale;
    entry->enabled = chain_mod_has_active_sources(entry);
    chain_mod_apply_effective_value(inst, entry, 0);
    return 0;
}

/* Absolute modulation: the source dictates the value outright.
 *
 * Shares every guard, the param-info lookup, the throttle and the base capture
 * with chain_mod_emit_value -- the only difference is that the contribution is
 * the value itself and is flagged as replacing the base. Disabling it goes
 * through the ordinary clear path, so the parameter returns to the knob with a
 * forced write rather than sticking wherever the lane stopped. */
int chain_mod_emit_override(void *ctx,
                            const char *source_id,
                            const char *target,
                            const char *param,
                            float value,
                            int enabled) {
    chain_instance_t *inst = (chain_instance_t *)ctx;
    if (!inst || !source_id || !target || !param) return -1;

    if (!enabled) {
        chain_mod_clear_source(inst, source_id);
        return 0;
    }
    if (!chain_mod_source_id_fits(inst, source_id)) return -1;

    chain_param_info_t *pinfo = find_param_by_key(inst, target, param);
    if (!pinfo) {
        mod_target_state_t *stale = chain_mod_find_target_entry(inst, target, param);
        if (stale && stale->active) {
            chain_mod_remove_source_contribution(stale, source_id);
            if (!chain_mod_has_active_sources(stale)) {
                chain_mod_clear_target_entry(inst, stale, 0);
            }
        }
        return -1;
    }
    mod_target_state_t *entry = chain_mod_alloc_target_entry(inst, target, param);
    if (!entry) return -1;
    mod_source_contribution_t *source_entry =
        chain_mod_find_or_alloc_source_contribution(entry, source_id);
    if (!source_entry) return -1;

    if (!entry->enabled) {
        float base = pinfo->default_val;
        char val_buf[64];
        if (chain_mod_get_param_string(inst, target, param, val_buf, sizeof(val_buf)) > 0) {
            base = dsp_value_to_float(val_buf, pinfo, base);
        }
        entry->base_value = chain_mod_clampf(base, pinfo->min_val, pinfo->max_val);
    }
    entry->type = pinfo->type;
    entry->min_val = pinfo->min_val;
    entry->max_val = pinfo->max_val;

    source_entry->is_override = 1;
    source_entry->contribution = chain_mod_clampf(value, pinfo->min_val, pinfo->max_val);
    entry->enabled = chain_mod_has_active_sources(entry);
    chain_mod_apply_effective_value(inst, entry, 0);
    return 0;
}

/*
 * A SCENE MORPH: the two ends, resolved against the live base at recompute.
 *
 * Same guards, param lookup, base capture and throttle as
 * chain_mod_emit_override. What differs is that the value is NOT computed
 * here -- the ends are stored and chain_mod_recompute_effective interpolates
 * from entry->base_value, so a knob write (which updates base) moves the
 * unlocked end with no re-emit. Returns -1 when the component does not declare
 * the param (yet): the caller retries on its revalidation pass.
 */
int chain_mod_emit_morph(chain_instance_t *inst, const char *source_id,
                         const char *target, const char *param,
                         int has_a, float a, int has_b, float b, float x) {
    if (!inst || !source_id || !target || !param) return -1;
    if (!has_a && !has_b) {
        chain_mod_clear_source_at(inst, source_id, target, param);
        return 0;
    }
    if (!chain_mod_source_id_fits(inst, source_id)) return -1;

    /* FAST PATH: already engaged. A fader sweep re-emits every locked pair on
     * every block, and the param lookup below is a scan of the component's
     * chain_params -- the one cost in this that grows with the module. The
     * range was captured when the entry engaged. */
    {
        mod_target_state_t *entry = chain_mod_find_target_entry(inst, target, param);
        mod_source_contribution_t *se = entry && entry->enabled
            ? chain_mod_find_source_contribution(entry, source_id) : NULL;
        if (se && se->is_morph) {
            se->morph_has_a = has_a;
            se->morph_has_b = has_b;
            se->morph_a = chain_mod_clampf(a, entry->min_val, entry->max_val);
            se->morph_b = chain_mod_clampf(b, entry->min_val, entry->max_val);
            se->morph_x = x;
            if (scene_takeover_expired(&se->takeover, x)) se->takeover.on = 0;
            chain_mod_apply_effective_value(inst, entry, 0);
            return 0;
        }
    }

    chain_param_info_t *pinfo = find_param_by_key(inst, target, param);
    if (!pinfo) {
        chain_mod_clear_source_at(inst, source_id, target, param);
        return -1;
    }
    mod_target_state_t *entry = chain_mod_alloc_target_entry(inst, target, param);
    if (!entry) return -1;
    mod_source_contribution_t *source_entry =
        chain_mod_find_or_alloc_source_contribution(entry, source_id);
    if (!source_entry) return -1;

    if (!entry->enabled) {
        float base = pinfo->default_val;
        char val_buf[64];
        if (chain_mod_get_param_string(inst, target, param, val_buf, sizeof(val_buf)) > 0) {
            base = dsp_value_to_float(val_buf, pinfo, base);
        }
        entry->base_value = chain_mod_clampf(base, pinfo->min_val, pinfo->max_val);
    }
    entry->type = pinfo->type;
    entry->min_val = pinfo->min_val;
    entry->max_val = pinfo->max_val;

    source_entry->is_morph = 1;
    source_entry->morph_has_a = has_a;
    source_entry->morph_has_b = has_b;
    source_entry->morph_a = chain_mod_clampf(a, pinfo->min_val, pinfo->max_val);
    source_entry->morph_b = chain_mod_clampf(b, pinfo->min_val, pinfo->max_val);
    source_entry->morph_x = x;
    entry->enabled = chain_mod_has_active_sources(entry);
    chain_mod_apply_effective_value(inst, entry, 0);
    return 0;
}

/*
 * THE LIVE TAKEOVER (scene_morph.h): a knob write to a param `source_id`'s
 * MORPH is driving anchors it at the fader position. Called BEFORE the base
 * takes the write, so the old base is still here to measure the turn against.
 * Returns 1 when an anchor was set.
 */
int chain_mod_scene_takeover(chain_instance_t *inst, const char *source_id,
                             const char *target, const char *param, float new_base) {
    mod_target_state_t *entry = chain_mod_find_target_entry(inst, target, param);
    if (!entry || !entry->active) return 0;
    mod_source_contribution_t *se = chain_mod_find_source_contribution(entry, source_id);
    if (!se || !se->is_morph) return 0;
    const int kind = entry->type == KNOB_TYPE_ENUM ? SCENE_KIND_ENUM
                   : entry->type == KNOB_TYPE_INT  ? SCENE_KIND_INT : SCENE_KIND_FLOAT;
    /* What is heard, less the LFO offsets that sum on top of it. */
    float heard_base = entry->base_value;
    for (int i = 0; i < MAX_MOD_SOURCES_PER_TARGET; i++)
        if (entry->sources[i].active && entry->sources[i].is_override)
            heard_base = entry->sources[i].contribution;
    const float va = se->morph_has_a ? se->morph_a : heard_base;
    const float vb = se->morph_has_b ? se->morph_b : heard_base;
    const float heard = se->takeover.on
        ? scene_takeover_value(&se->takeover, va, vb, se->morph_x, kind)
        : scene_morph_value(se->morph_has_a, se->morph_a, se->morph_has_b, se->morph_b,
                            heard_base, se->morph_x, kind);
    se->takeover.k = scene_takeover_k(heard, entry->base_value,
                                      chain_mod_clampf(new_base, entry->min_val, entry->max_val),
                                      kind, entry->min_val, entry->max_val);
    se->takeover.x0 = se->morph_x;
    se->takeover.on = 1;
    return 1;
}

/* Every anchor `source_id` holds goes: the scene changed, or an edit armed. */
void chain_mod_clear_takeovers(chain_instance_t *inst, const char *source_id) {
    for (int t = 0; t < inst->mod_target_count && t < MAX_MOD_TARGETS; t++) {
        mod_target_state_t *entry = &inst->mod_targets[t];
        if (!entry->active) continue;
        mod_source_contribution_t *se = chain_mod_find_source_contribution(entry, source_id);
        if (se && se->takeover.on) {
            se->takeover.on = 0;
            chain_mod_apply_effective_value(inst, entry, 1);
        }
    }
}

/* Put the KNOB's value (the base) into the module without touching the entry:
 * a state blob read right after this records what the user set rather than
 * where a modulation happens to be. The caller re-applies the effective value
 * with chain_mod_apply_effective_value(..., 1) once it has read. */
void chain_mod_write_base(chain_instance_t *inst, mod_target_state_t *entry) {
    if (!inst || !entry || !entry->active) return;
    char val_str[32];
    if (entry->type == KNOB_TYPE_INT || entry->type == KNOB_TYPE_ENUM)
        snprintf(val_str, sizeof(val_str), "%d", (int)entry->base_value);
    else
        snprintf(val_str, sizeof(val_str), "%.6f", entry->base_value);
    chain_mod_set_param_string(inst, entry->target, entry->param, val_str);
}

/*
 * A `<comp>:state` READ SAVES THE KNOB, WHATEVER IS DRIVING THE PARAM.
 *
 * A module serialises what it holds, and a modulated param holds the
 * modulation: a lane's value, a scene's morph, an LFO's swing. Every save path
 * (slot autosave, User Presets, the snapshot) reads that blob, so without this
 * the file records automation instead of the knob -- and after a reload the
 * knob "returns" to a snapshot of wherever the lane was. This used to exist
 * for scene sources only, and only while a scene bank was loaded.
 *
 * swap_in puts every modulated param's BASE into the module and returns how
 * many it touched; the caller reads, then swap_out re-applies the effective
 * values with a forced write. Same call, same thread (the SPI callback), no
 * audio block in between, so nothing is heard.
 */
int chain_mod_state_swap_in(chain_instance_t *inst, const char *target) {
    if (!inst || !target) return 0;
    int n = 0;
    for (int i = 0; i < inst->mod_target_count && i < MAX_MOD_TARGETS; i++) {
        mod_target_state_t *e = &inst->mod_targets[i];
        if (!e->active || !e->enabled || strcmp(e->target, target) != 0) continue;
        if (!chain_mod_has_active_sources(e)) continue;
        chain_mod_write_base(inst, e);
        n++;
    }
    return n;
}

void chain_mod_state_swap_out(chain_instance_t *inst, const char *target) {
    if (!inst || !target) return;
    for (int i = 0; i < inst->mod_target_count && i < MAX_MOD_TARGETS; i++) {
        mod_target_state_t *e = &inst->mod_targets[i];
        if (!e->active || !e->enabled || strcmp(e->target, target) != 0) continue;
        if (!chain_mod_has_active_sources(e)) continue;
        chain_mod_apply_effective_value(inst, e, 1);
    }
}

/*
 * A BULK WRITE landed on `target` (scene_write_is_bulk: a state blob, a preset,
 * a file load) and replaced its knobs wholesale. Every base captured from it is
 * the knob as it stood BEFORE, so a later release, or the swap above on the
 * next save, would write the old value back over the one just loaded. Re-read
 * each modulated param's base from the module -- which holds the load, nothing
 * having re-applied since -- and put the modulation back on top of it. A live
 * takeover anchored the old knob, so it goes too.
 */
void chain_mod_rebase_target(chain_instance_t *inst, const char *target) {
    if (!inst || !target) return;
    for (int i = 0; i < inst->mod_target_count && i < MAX_MOD_TARGETS; i++) {
        mod_target_state_t *e = &inst->mod_targets[i];
        if (!e->active || strcmp(e->target, target) != 0) continue;
        char vb[64];
        if (chain_mod_get_param_string(inst, e->target, e->param, vb, sizeof(vb)) > 0) {
            chain_param_info_t *pinfo = find_param_by_key(inst, e->target, e->param);
            float base = e->base_value;
            if (pinfo) {
                base = dsp_value_to_float(vb, pinfo, base);
            } else {
                char *end = NULL;
                float v = strtof(vb, &end);
                if (end && end != vb) base = v;
            }
            e->base_value = chain_mod_clampf(base, e->min_val, e->max_val);
        }
        for (int k = 0; k < MAX_MOD_SOURCES_PER_TARGET; k++) e->sources[k].takeover.on = 0;
        chain_mod_apply_effective_value(inst, e, 1);
    }
}

/* The set_param wrapper's half: "<component>:<bulk>" rebases that component. */
void chain_mod_after_set_param(void *ctx, const char *key) {
    const char *c = key ? strchr(key, ':') : NULL;
    if (!ctx || !c || !scene_write_is_bulk(c + 1)) return;
    char target[16];
    const size_t n = (size_t)(c - key);
    if (n == 0 || n >= sizeof(target)) return;
    memcpy(target, key, n);
    target[n] = '\0';
    chain_mod_rebase_target((chain_instance_t *)ctx, target);
}

int chain_mod_has_source(const mod_target_state_t *entry, const char *source_id) {
    if (!entry || !entry->active || !source_id) return 0;
    for (int i = 0; i < MAX_MOD_SOURCES_PER_TARGET; i++) {
        if (entry->sources[i].active && strcmp(entry->sources[i].source_id, source_id) == 0) return 1;
    }
    return 0;
}

/* Remove ONE source from ONE target -- chain_mod_clear_source takes it off
 * every target. The parameter returns to the knob with a forced write when
 * nothing else drives it, exactly as the whole-source clear does. */
void chain_mod_clear_source_at(chain_instance_t *inst, const char *source_id,
                               const char *target, const char *param) {
    mod_target_state_t *entry = chain_mod_find_target_entry(inst, target, param);
    if (!entry || !entry->active) return;
    if (!chain_mod_find_source_contribution(entry, source_id)) return;
    chain_mod_remove_source_contribution(entry, source_id);
    if (!chain_mod_has_active_sources(entry)) {
        chain_mod_clear_target_entry(inst, entry, 1);
        return;
    }
    entry->enabled = 1;
    chain_mod_apply_effective_value(inst, entry, 0);
}

void chain_mod_clear_source(void *ctx, const char *source_id) {
    chain_instance_t *inst = (chain_instance_t *)ctx;
    if (!inst) return;

    const int clear_all = (!source_id || source_id[0] == '\0');
    for (int i = 0; i < inst->mod_target_count && i < MAX_MOD_TARGETS; i++) {
        mod_target_state_t *entry = &inst->mod_targets[i];
        if (!entry->active) continue;

        if (clear_all) {
            chain_mod_clear_target_entry(inst, entry, 1);
            continue;
        }

        chain_mod_remove_source_contribution(entry, source_id);
        if (!chain_mod_has_active_sources(entry)) {
            chain_mod_clear_target_entry(inst, entry, 1);
            continue;
        }

        entry->enabled = 1;
        chain_mod_apply_effective_value(inst, entry, 0);
    }
}


/*
 * Scratch for the refresh below, deliberately NOT on the stack.
 *
 * chain_param_info_t is ~4.3 KB -- options[128][32] alone is 4 KB -- so
 * chain_param_info_t[MAX_CHAIN_PARAMS] is about 1.05 MB, and the answer buffer
 * is another SHADOW_PARAM_VALUE_LEN on top. As locals that was a ~1.2 MB stack
 * frame on a function reachable from a plugin entry point, i.e. from the SPI
 * callback, every MOD_PARAM_CACHE_REFRESH_MS.
 *
 * Static is safe here and heap is not: every caller reaches this through a
 * plugin entry point, which is the callback thread, and malloc on that thread
 * is a realtime violation. The function does not recurse. Keeping the
 * temporary separate from the destination is what preserves the failure
 * semantics -- a parse that fails must leave the previous cache intact, and
 * parsing straight into inst->synth_params would half-overwrite it.
 *
 * tests/host/test_param_buffers_not_on_stack.sh fails if either goes back.
 *
 * NO LONGER ONE THREAD. A slot's module load now runs on the shim's slot
 * loader (SCHED_OTHER) while the callback keeps rendering the other three
 * slots, so a load can reach this at the same moment another slot's
 * modulation does. The buffers are shared by every instance, so they are
 * guarded by a TRY-lock: the callback must never wait on the loader, and a
 * refresh that finds the scratch taken simply fails, which every caller
 * already handles (the metadata lookup misses and is retried after
 * MOD_PARAM_CACHE_REFRESH_MS).
 */
static char s_refresh_buf[SHADOW_PARAM_VALUE_LEN];
static chain_param_info_t s_refresh_parsed[MAX_CHAIN_PARAMS];
static int s_refresh_busy;

static int chain_mod_refresh_target_param_cache_locked(chain_instance_t *inst, const char *target);

int chain_mod_refresh_target_param_cache(chain_instance_t *inst, const char *target) {
    if (!inst || !target) return -1;
    if (__atomic_exchange_n(&s_refresh_busy, 1, __ATOMIC_ACQUIRE)) return -1;
    int r = chain_mod_refresh_target_param_cache_locked(inst, target);
    __atomic_store_n(&s_refresh_busy, 0, __ATOMIC_RELEASE);
    return r;
}

/* FNV-1a over the module's chain_params answer. 0 is reserved for "unknown". */
static uint64_t chain_params_text_hash(const char *buf, size_t len) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)buf[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

/*
 * Ask the module for chain_params and, if the answer differs from the one the
 * table was last refreshed from, parse it into the table.
 *
 * Returns the new count when the table was replaced, 0 when the answer is the
 * one already taken in (nothing to parse: a key that missed before still
 * misses), and -1 on failure.
 *
 * The 0 case is #711. find_param_by_key comes here on every metadata miss, at
 * most every MOD_PARAM_CACHE_REFRESH_MS, and a key the table cannot hold --
 * declared past MAX_CHAIN_PARAMS, or not declared at all -- misses every time.
 * Re-parsing an unchanged answer could never find it, and cost ~23 ms on the
 * SPI callback for a 309-key module, four times a second while a lane drove
 * the key. A changed answer still parses, which is what this refresh is for.
 *
 * A parse that fails still records the hash: that text has been tried, and
 * trying it again gives the same failure. The previous table stays.
 */
static int chain_mod_refresh_target_param_cache_locked(chain_instance_t *inst, const char *target) {

    char *buf = s_refresh_buf;
    const size_t buf_size = sizeof(s_refresh_buf);
    int result = -1;
    chain_param_info_t *parsed = s_refresh_parsed;
    chain_param_info_t *table = NULL;
    int *table_count = NULL;

    chain_param_refresh_t *rs = chain_param_refresh_state(inst, target);
    if (!rs) return -1;

    if (strcmp(target, "synth") == 0) {
        if (inst->synth_plugin_v2 && inst->synth_instance && inst->synth_plugin_v2->get_param) {
            result = inst->synth_plugin_v2->get_param(inst->synth_instance, "chain_params", buf, (int)buf_size);
        }
        table = inst->synth_params;
        table_count = &inst->synth_param_count;
    } else if (strncmp(target, "midi_fx", 7) == 0) {
        int midi_fx_slot = 0;
        if (target[7] != '\0') {
            midi_fx_slot = atoi(target + 7) - 1;
        }
        if (midi_fx_slot < 0 || midi_fx_slot >= MAX_MIDI_FX || midi_fx_slot >= inst->midi_fx_count) return -1;
        if (!inst->midi_fx_plugins[midi_fx_slot] || !inst->midi_fx_instances[midi_fx_slot]) return -1;

        result = inst->midi_fx_plugins[midi_fx_slot]->get_param(inst->midi_fx_instances[midi_fx_slot],
                                                                "chain_params",
                                                                buf,
                                                                (int)buf_size);
        table = inst->midi_fx_params[midi_fx_slot];
        table_count = &inst->midi_fx_param_counts[midi_fx_slot];
    } else if (strncmp(target, "fx", 2) == 0) {
        int fx_slot = atoi(target + 2) - 1;
        if (fx_slot < 0 || fx_slot >= MAX_AUDIO_FX || fx_slot >= inst->fx_count) return -1;

        if (inst->fx_is_v2[fx_slot] && inst->fx_plugins_v2[fx_slot] &&
            inst->fx_instances[fx_slot] && inst->fx_plugins_v2[fx_slot]->get_param) {
            result = inst->fx_plugins_v2[fx_slot]->get_param(inst->fx_instances[fx_slot], "chain_params", buf, (int)buf_size);
        }
        table = inst->fx_params[fx_slot];
        table_count = &inst->fx_param_counts[fx_slot];
    } else {
        return -1;
    }

    if (result <= 0 || !table) return -1;

    uint64_t h = chain_params_text_hash(buf, strnlen(buf, buf_size));
    if (rs->json_hash == h) return 0;
    rs->json_hash = h;

    int parsed_count = parse_chain_params_array_json(buf, parsed, MAX_CHAIN_PARAMS);
    if (parsed_count < 0) return -1;
    memcpy(table, parsed, sizeof(chain_param_info_t) * (size_t)parsed_count);
    *table_count = parsed_count;
    return parsed_count;
}

/*
 * Match a modulation key against chain_params metadata.
 * Supports exact matches and child-prefixed keys (e.g. nvram_tone_0_cutofffrequency)
 * where metadata may only expose the suffix key (e.g. cutofffrequency).
 */

/* Pushed by the shim once per block, per slot, BEFORE the idle gate.
 *
 * valid == 0 means "we could not tell where in the clip we are" -- which is
 * not phase 0 and must never be used as one. A lane on an unanchored track
 * stays silent and refuses to record; see clip_state.h.
 *
 * Resolved by dlsym rather than added to host_api_v1_t: the front of that
 * struct's `reserved` tail is +120, the offset a shipped breakbeat build
 * calls as get_project_bpm(), and a live pointer there boot-loops the device.
 *
 * The fingerprint crosses as four doubles rather than the struct so the shim
 * never has to agree with lane_store.h's layout. The signature is final: it
 * carries the fingerprint from this commit even though Task 6 is what fills
 * its note fields, so no later task has to re-edit the cast, the call and the
 * pin test for no behaviour.
 *
 * Lives beside the modulation bus rather than in chain_host.c because this is
 * the lane engine's clock and the bus is what consumes it -- and chain_host.c
 * is pinned under 2900 lines by tests/host/test_chain_host_file_split.sh.
 *
 * RT: SPI callback. Stores only. */
__attribute__((visibility("default")))
void chain_set_clip_phase(void *instance, int valid, double phase_beats,
                          double loop_len, int track, int clip_slot,
                          int fp_valid, const double *fp /* 4 doubles */) {
    chain_instance_t *inst = (chain_instance_t *)instance;
    if (!inst) return;
    inst->clip_phase_valid = valid ? 1 : 0;
    /* UNKNOWN is stored as NaN, not as the caller's zeroed locals. The gate is
     * clip_phase_valid, but a reader that forgets it must not find a usable
     * number: 0.0 is a legal phase (the loop start), so a missed gate would
     * play every lane's first breakpoint forever, in silence. NaN makes the
     * unknown self-enforcing -- lane_eval rejects a non-finite phase and
     * lane_tick's `!(clip_loop_len > 0.0)` rejects a NaN length, both by
     * comparisons NaN cannot pass. */
    inst->clip_phase_beats = valid ? phase_beats : NAN;
    inst->clip_loop_len = valid ? loop_len : NAN;
    /* THE WINDOW'S START, AND WHY THE SEAM DID NOT GROW AN ARGUMENT.
     *
     * fp[0] is the clip's loop_start, from the same parse, in the same call --
     * the fingerprint's geometry half. This entry point is DLSYM'd, so adding
     * a parameter is the one change that cannot be made safely: a chain .so
     * and a shim that disagree about the signature is precisely the breakbeat
     * header drift that boot-looped a device, and here the callee would read
     * an uninitialised register as a loop start. So the number is taken from
     * an argument that already exists.
     *
     * A valid phase implies fp_valid -- shadow_slot_clip_phase sets the
     * fingerprint BEFORE it checks the anchor -- so the window is never
     * unknown while the phase is known. NaN if it is, for the same reason the
     * phase is: a missed gate must not find a usable number. */
    /* AND A PROVISIONAL CLIP'S ORIGIN IS 0, not unknown.
     *
     * `valid && !fp_valid` is the PROVISIONAL state -- a phase we can compute
     * against a clip Move has not written to Song.abl yet, so there is no
     * loop.start to read. NaN there meant lane_tick's own guard
     * (`!(clip_loop_start >= 0.0)`) refused, so a clip made in the step editor
     * could be RECORDED into and never HEARD: measured on hardware 2026-09-15,
     * a p-lock landed instantly and did not play for 7.1 seconds, all of it
     * waiting for the file.
     *
     * Zero is not a guess. It is the same assumption `origin_pending` already
     * makes when a take is recorded blind -- lane_adopt_fingerprint re-origins
     * those points by the real loop.start when the clip appears -- so the
     * write side has always believed it. Playback believing something else is
     * what made a take inaudible; one of the two had to move, and the honest
     * one to move is the side that was refusing on a technicality.
     *
     * Still NaN when the phase itself is unknown: an unknown origin under an
     * unknown phase must not become a usable number. */
    inst->clip_loop_start = (valid && fp_valid && fp) ? fp[0]
                          : (valid ? 0.0 : NAN);
    inst->lane_track = track;
    inst->lane_clip_slot = clip_slot;
    inst->clip_fp_valid = (fp_valid && fp) ? 1 : 0;
    if (fp_valid && fp) {
        inst->clip_fp.loop_start = fp[0];
        inst->clip_fp.loop_len   = fp[1];
        inst->clip_fp.note_count = (int)fp[2];
        inst->clip_fp.first_note = (int)fp[3];
    }
}

/* A deleted clip ORPHANS its lanes. It does not delete them.
 *
 * Move saves Song.abl about 35 s after an edit, so "absent from the file" is a
 * statement about the last save, not about the user's intent. Deleting recorded
 * automation on the strength of a file diff inside that window is the wrong
 * direction to fail in, and a lane is small. Pruning is only ever an explicit
 * user action (Clear Lanes).
 *
 * No release here: lane_eval already refuses an orphaned lane, so the next
 * lane_tick hands the parameter back through the one-shot release path every
 * other silencing uses. Emitting one from here would be a second release site
 * with its own once-only rule to get wrong.
 *
 * Marks by (track, slot), never by track alone -- a track carries a lane per
 * clip position, and orphaning the lot is indistinguishable to the user from
 * losing them.
 *
 * RT: called from the shim's per-slot loop, like chain_set_clip_phase. The
 * worker only ever publishes the mask; it never reaches into the instance,
 * because v2_set_param IS the SPI callback and the instance is only safe while
 * RT is its single writer. */
__attribute__((visibility("default")))
void chain_set_clip_deleted(void *instance, int track, int slot) {
    chain_instance_t *inst = (chain_instance_t *)instance;
    if (!inst) return;
    for (int i = 0; i < LANE_MAX; i++) {
        lane_t *ln = &inst->lanes.lanes[i];
        if (!ln->used) continue;
        if (ln->track != track || ln->slot != slot) continue;
        ln->orphaned = 1;
    }
}
