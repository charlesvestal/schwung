/*
 * Signal Chain — parameter metadata, parsing, smoothing, knob mapping.
 * Split from chain_host.c (2026-06 cleanup step 10); pure relocation,
 * no behavior change. Shared types/decls live in chain_internal.h.
 */

#include "chain_internal.h"

/*
 * Format a parameter value for display based on its metadata.
 * Returns length of formatted string, or -1 on error.
 */
int format_param_value(chain_param_info_t *param, float value, char *buf, int buf_len) {
    if (!param || !buf || buf_len < 2) return -1;

    if (param->type == KNOB_TYPE_ENUM) {
        /* Use option label for enums */
        int idx = (int)value;
        if (idx >= 0 && idx < param->option_count) {
            int len = strlen(param->options[idx]);
            if (len >= buf_len) len = buf_len - 1;
            memcpy(buf, param->options[idx], len);
            buf[len] = '\0';
            return len;
        }
        /* Fallback for out-of-range enum */
        snprintf(buf, buf_len, "%d", idx);
        return strlen(buf);
    }

    /* Scale 0-1 values to 0-100 for percentage display */
    float display_value = value;
    if (strcmp(param->unit, "%") == 0 && param->max_val <= 1.0f) {
        display_value = value * 100.0f;
    }

    /* Format numeric value */
    char val_str[32];
    if (param->display_format[0]) {
        /* Use custom format */
        snprintf(val_str, sizeof(val_str), param->display_format, display_value);
    } else {
        /* Use defaults based on type */
        if (param->type == KNOB_TYPE_FLOAT) {
            snprintf(val_str, sizeof(val_str), "%.2f", display_value);
        } else {
            snprintf(val_str, sizeof(val_str), "%d", (int)display_value);
        }
    }

    /* Add unit suffix if present */
    if (param->unit[0]) {
        snprintf(buf, buf_len, "%s %s", val_str, param->unit);
    } else {
        snprintf(buf, buf_len, "%s", val_str);
    }

    return strlen(buf);
}

/* Find or create a smoothed parameter slot */
static smooth_param_t* smoother_get_param(param_smoother_t *smoother, const char *key) {
    /* Look for existing */
    for (int i = 0; i < smoother->count; i++) {
        if (strcmp(smoother->params[i].key, key) == 0) {
            return &smoother->params[i];
        }
    }
    /* Create new if space */
    if (smoother->count < MAX_SMOOTH_PARAMS) {
        smooth_param_t *p = &smoother->params[smoother->count++];
        strncpy(p->key, key, MAX_NAME_LEN - 1);
        p->key[MAX_NAME_LEN - 1] = '\0';
        p->target = 0.0f;
        p->current = 0.0f;
        p->active = 0;
        return p;
    }
    return NULL;
}

/* Set a parameter target value for smoothing */
void smoother_set_target(param_smoother_t *smoother, const char *key, float value) {
    smooth_param_t *p = smoother_get_param(smoother, key);
    if (p) {
        /* Always jump current to new value.  The hierarchy editor uses a
         * read-modify-write cycle: it reads the plugin's current value,
         * applies a delta, and writes back.  If current lags behind target
         * (as it does with interpolation), render_block overwrites the
         * plugin value with the lagged current, and the next UI read sees
         * that lagged value — making the parameter appear stuck near 0. */
        p->current = value;
        p->target = value;
        p->active = 1;
    }
}

/* Update all smoothed parameters toward their targets, returns 1 if any changed */
int smoother_update(param_smoother_t *smoother) {
    int changed = 0;
    for (int i = 0; i < smoother->count; i++) {
        smooth_param_t *p = &smoother->params[i];
        if (p->active) {
            float diff = p->target - p->current;
            if (fabsf(diff) > 0.0001f) {
                p->current += diff * SMOOTH_COEFF;
                changed = 1;
            } else {
                p->current = p->target;
            }
        }
    }
    return changed;
}

/* Reset smoother state */
void smoother_reset(param_smoother_t *smoother) {
    smoother->count = 0;
    memset(smoother->params, 0, sizeof(smoother->params));
}

/* Check if a string looks like a float value (for smoothing eligibility) */
int is_smoothable_float(const char *val, float *out_value) {
    if (!val || !val[0]) return 0;

    /* Skip if it's clearly not a number */
    char c = val[0];
    if (c != '-' && c != '.' && (c < '0' || c > '9')) return 0;

    char *endptr;
    float f = strtof(val, &endptr);

    /* Must have parsed something and no trailing garbage (except whitespace) */
    if (endptr == val) return 0;
    while (*endptr == ' ' || *endptr == '\t') endptr++;
    if (*endptr != '\0') return 0;

    /* Don't smooth integer-like values (presets, indices) */
    if (f == (int)f && f >= 0 && f < 1000) {
        /* Could be an index - only smooth if it's in 0-1 range or has decimal */
        if (strchr(val, '.') == NULL && (f < 0.0f || f > 1.0f)) {
            return 0;  /* Likely an integer index, don't smooth */
        }
    }

    if (out_value) *out_value = f;
    return 1;
}

static int parse_param_object(const char *param_json, chain_param_info_t *param) {
    memset(param, 0, sizeof(chain_param_info_t));

    /* Find end of this JSON object (brace-depth tracking) */
    int brace_depth = 0;
    const char *param_obj_end = param_json;
    do {
        if (*param_obj_end == '{') brace_depth++;
        if (*param_obj_end == '}') brace_depth--;
        param_obj_end++;
    } while (brace_depth > 0 && *param_obj_end);

    /* Extract key (required) */
    const char *key_start = bounded_strstr(param_json, param_obj_end, "\"key\"");
    if (!key_start) return -1;
    key_start = strchr(key_start, ':');
    if (!key_start) return -1;
    key_start = strchr(key_start, '"');
    if (!key_start) return -1;
    key_start++;
    const char *key_end = strchr(key_start, '"');
    if (!key_end) return -1;
    int key_len = key_end - key_start;
    if (key_len >= sizeof(param->key)) key_len = sizeof(param->key) - 1;
    memcpy(param->key, key_start, key_len);
    param->key[key_len] = '\0';

    /* Extract label/name (required) */
    const char *label_start = bounded_strstr(param_json, param_obj_end, "\"label\"");
    if (!label_start) label_start = bounded_strstr(param_json, param_obj_end, "\"name\"");
    if (label_start) {
        label_start = strchr(label_start, ':');
        if (label_start) {
            label_start = strchr(label_start, '"');
            if (label_start) {
                label_start++;
                const char *label_end = strchr(label_start, '"');
                if (label_end) {
                    int len = label_end - label_start;
                    if (len >= sizeof(param->name)) len = sizeof(param->name) - 1;
                    memcpy(param->name, label_start, len);
                    param->name[len] = '\0';
                }
            }
        }
    }

    /* Extract type (required) */
    const char *type_start = bounded_strstr(param_json, param_obj_end, "\"type\"");
    if (!type_start) return -1;
    type_start = strchr(type_start, ':');
    if (!type_start) return -1;
    type_start = strchr(type_start, '"');
    if (!type_start) return -1;
    type_start++;

    if (strncmp(type_start, "float", 5) == 0) {
        param->type = KNOB_TYPE_FLOAT;
    } else if (strncmp(type_start, "int", 3) == 0) {
        param->type = KNOB_TYPE_INT;
    } else if (strncmp(type_start, "enum", 4) == 0) {
        param->type = KNOB_TYPE_ENUM;
    } else {
        return -1;
    }

    /* Extract min (optional for enum) */
    const char *min_start = bounded_strstr(param_json, param_obj_end, "\"min\"");
    if (min_start) {
        min_start = strchr(min_start, ':');
        if (min_start) {
            param->min_val = atof(min_start + 1);
        }
    }

    /* Extract max (optional for enum) */
    const char *max_start = bounded_strstr(param_json, param_obj_end, "\"max\"");
    if (max_start) {
        max_start = strchr(max_start, ':');
        if (max_start) {
            param->max_val = atof(max_start + 1);
        }
    }

    /* Extract default (optional) */
    const char *default_start = bounded_strstr(param_json, param_obj_end, "\"default\"");
    if (default_start) {
        default_start = strchr(default_start, ':');
        if (default_start) {
            param->default_val = atof(default_start + 1);
        }
    } else {
        /* Default to min for numeric, 0 for enum */
        param->default_val = (param->type == KNOB_TYPE_ENUM) ? 0 : param->min_val;
    }

    /* Extract step (optional) */
    const char *step_start = bounded_strstr(param_json, param_obj_end, "\"step\"");
    if (step_start) {
        step_start = strchr(step_start, ':');
        if (step_start) {
            param->step = atof(step_start + 1);
        }
    } else {
        /* Default step values */
        if (param->type == KNOB_TYPE_FLOAT) {
            param->step = 0.0015f;
        } else {
            param->step = 1.0f;
        }
    }

    /* Extract unit (optional) */
    const char *unit_start = bounded_strstr(param_json, param_obj_end, "\"unit\"");
    if (unit_start) {
        unit_start = strchr(unit_start, ':');
        if (unit_start) {
            unit_start = strchr(unit_start, '"');
            if (unit_start) {
                unit_start++;
                const char *unit_end = strchr(unit_start, '"');
                if (unit_end) {
                    int len = unit_end - unit_start;
                    if (len >= sizeof(param->unit)) len = sizeof(param->unit) - 1;
                    memcpy(param->unit, unit_start, len);
                    param->unit[len] = '\0';
                }
            }
        }
    }

    /* Extract display_format (optional) */
    const char *format_start = bounded_strstr(param_json, param_obj_end, "\"display_format\"");
    if (format_start) {
        format_start = strchr(format_start, ':');
        if (format_start) {
            format_start = strchr(format_start, '"');
            if (format_start) {
                format_start++;
                const char *format_end = strchr(format_start, '"');
                if (format_end) {
                    int len = format_end - format_start;
                    if (len >= sizeof(param->display_format)) len = sizeof(param->display_format) - 1;
                    memcpy(param->display_format, format_start, len);
                    param->display_format[len] = '\0';
                }
            }
        }
    }

    /* Extract options array (for enums) */
    if (param->type == KNOB_TYPE_ENUM) {
        const char *options_start = bounded_strstr(param_json, param_obj_end, "\"options\"");
        if (options_start) {
            options_start = strchr(options_start, '[');
            if (options_start) {
                options_start++;
                param->option_count = 0;

                /* Parse each option string */
                const char *opt = options_start;
                while (param->option_count < MAX_ENUM_OPTIONS) {
                    opt = strchr(opt, '"');
                    if (!opt || opt > strstr(options_start, "]")) break;
                    opt++;
                    const char *opt_end = strchr(opt, '"');
                    if (!opt_end) break;

                    int len = opt_end - opt;
                    if (len >= 32) len = 31;
                    memcpy(param->options[param->option_count], opt, len);
                    param->options[param->option_count][len] = '\0';
                    param->option_count++;

                    opt = opt_end + 1;
                }
            }
        }

        /* Set max_val for enums to option_count - 1 */
        if (param->option_count > 0) {
            param->max_val = (float)(param->option_count - 1);
        }
    }

    /*
     * Extract max_param — RECORDED BUT NOT IMPLEMENTED, deliberately.
     *
     * Eight modules declare it (sf2, hush1, hera, surge, moog, minijv, helm,
     * eucalypso) and NOTHING has ever consumed it: it is parsed into the struct
     * here and read by no one, in C or in JS. Its only effect was the marker
     * below, `max_val = -1`, which chain_host serialises literally — so sf2
     * shipped `{"min":0,"max":-1}`, an inverted range, and the rest lost their
     * declared bound. A field that silently corrupts what it decorates is worse
     * than one that does nothing, so the marker is gone and the declared max
     * (or the type default) now stands.
     *
     * It is NOT implemented because the two real uses disagree about what the
     * referenced key means, and picking one would be guessing at someone else's
     * intent:
     *
     *   preset       max_param="preset_count"  -> wants count - 1  (7 modules)
     *   laneN_pulses max_param="laneN_steps"   -> wants the value  (eucalypso)
     *
     * Modules should publish a real `max` instead. Every one of these builds
     * its chain_params string at runtime, so it already knows the number at the
     * moment it serialises — see docs/MODULES.md.
     */
    const char *max_param_start = bounded_strstr(param_json, param_obj_end, "\"max_param\"");
    if (max_param_start) {
        max_param_start = strchr(max_param_start, ':');
        if (max_param_start) {
            max_param_start = strchr(max_param_start, '"');
            if (max_param_start) {
                max_param_start++;
                const char *max_param_end = strchr(max_param_start, '"');
                if (max_param_end) {
                    int len = max_param_end - max_param_start;
                    if (len >= sizeof(param->max_param)) len = sizeof(param->max_param) - 1;
                    memcpy(param->max_param, max_param_start, len);
                    param->max_param[len] = '\0';
                    /*
                     * These declarations pair max_param with NO literal "max"
                     * (sf2, hush1), so dropping the marker would leave max_val
                     * at its memset 0 — a 0..0 knob that cannot move, which is
                     * no better than the inverted range we are removing. Fall
                     * back to the same default a max-less int already gets in
                     * parse_chain_params_array_json below, so the param behaves
                     * like every other unbounded int rather than like a bug.
                     * Only reached when max_param is declared; nothing else
                     * changes.
                     */
                    if (!bounded_strstr(param_json, param_obj_end, "\"max\"")) {
                        param->max_val = (param->type == KNOB_TYPE_FLOAT) ? 1.0f : 9999.0f;
                    }
                }
            }
        }
    }

    return 0;
}

/*
 * Parse params array from a single level.
 * Recursively processes nested levels if needed.
 */
static int parse_level_params(const char *level_json, chain_param_info_t *out_params, int *param_count, int max_params) {
    /* Find params array in this level */
    const char *params = strstr(level_json, "\"params\"");
    if (!params) return 0;

    const char *arr_open = strchr(params, '[');
    if (!arr_open) return 0;

    /* Find matching ] for the params array using bracket-depth tracking.
     * This prevents iteration from escaping into knobs or other fields. */
    const char *arr_end = arr_open + 1;
    int bracket_depth = 1;
    while (*arr_end && bracket_depth > 0) {
        if (*arr_end == '[') bracket_depth++;
        else if (*arr_end == ']') bracket_depth--;
        if (bracket_depth > 0) arr_end++;
    }
    /* arr_end now points at the matching ] */

    /* Iterate through params array, bounded by arr_end */
    const char *param_start = arr_open + 1;
    while (*param_count < max_params && param_start < arr_end) {
        /* Skip whitespace */
        while (param_start < arr_end && (*param_start == ' ' || *param_start == '\t' || *param_start == '\n' || *param_start == '\r')) param_start++;

        /* Check for end of array */
        if (param_start >= arr_end || *param_start == ']') break;

        /* Check if this is an object */
        if (*param_start == '{') {
            /* Find end of this object */
            int brace_depth = 0;
            const char *param_end = param_start;
            do {
                if (*param_end == '{') brace_depth++;
                if (*param_end == '}') brace_depth--;
                param_end++;
            } while (brace_depth > 0 && *param_end);

            /* Only parse if object is within the params array */
            if (param_end <= arr_end + 1) {
                /* Check if this is a param definition (has "type" key within this object) */
                if (bounded_strstr(param_start, param_end, "\"type\"")) {
                    if (parse_param_object(param_start, &out_params[*param_count]) == 0) {
                        (*param_count)++;
                    }
                }
            }
            /* Skip navigation items (they don't define params) */

            param_start = param_end;
        } else if (*param_start == '"') {
            /* String reference - skip (already defined elsewhere) */
            const char *close_quote = strchr(param_start + 1, '"');
            if (close_quote && close_quote < arr_end) {
                param_start = close_quote + 1;
            } else {
                break;
            }
        } else {
            param_start++;
            continue;
        }

        /* Skip comma (bounded) */
        while (param_start < arr_end && *param_start != ',' && *param_start != ']') param_start++;
        if (param_start >= arr_end || *param_start == ']') break;
        param_start++;
    }

    return 0;
}

/*
 * Parse parameters from ui_hierarchy structure.
 * Extracts param definitions from shared_params and all levels.
 */
static int parse_hierarchy_params(const char *json, chain_param_info_t *out_params, int max_params) {
    int param_count = 0;

    /* Find ui_hierarchy section */
    const char *hierarchy = strstr(json, "\"ui_hierarchy\"");
    if (!hierarchy) return 0;

    /* Parse shared_params if present */
    const char *shared = strstr(hierarchy, "\"shared_params\"");
    if (shared) {
        shared = strchr(shared, '[');
        if (shared) {
            shared++;

            /* Iterate through shared_params array */
            const char *param_start = shared;
            while (param_count < max_params) {
                /* Skip whitespace */
                while (*param_start == ' ' || *param_start == '\t' || *param_start == '\n') param_start++;

                /* Check for end of array */
                if (*param_start == ']') break;

                /* Check if this is an object (not a string reference) */
                if (*param_start == '{') {
                    /* Find end of this object */
                    int brace_depth = 0;
                    const char *param_end = param_start;
                    do {
                        if (*param_end == '{') brace_depth++;
                        if (*param_end == '}') brace_depth--;
                        param_end++;
                    } while (brace_depth > 0 && *param_end);

                    /* Parse this param object */
                    if (parse_param_object(param_start, &out_params[param_count]) == 0) {
                        param_count++;
                    }

                    param_start = param_end;
                } else if (*param_start == '"') {
                    /* String reference - skip for now (just advance past it) */
                    param_start = strchr(param_start + 1, '"');
                    if (param_start) param_start++;
                }

                /* Skip comma */
                param_start = strchr(param_start, ',');
                if (!param_start) break;
                param_start++;
            }
        }
    }

    /* Parse params from all levels */
    const char *levels = strstr(hierarchy, "\"levels\"");
    if (levels) {
        const char *levels_open = strchr(levels, '{');
        if (levels_open) {
            /* Find end of levels object using brace-depth tracking */
            int levels_depth = 0;
            const char *levels_end = levels_open;
            do {
                if (*levels_end == '{') levels_depth++;
                if (*levels_end == '}') levels_depth--;
                levels_end++;
            } while (levels_depth > 0 && *levels_end);

            /* Iterate through each level object, bounded by levels_end */
            const char *level_start = levels_open + 1;
            while (param_count < max_params && level_start < levels_end) {
                /* Skip to next level definition */
                level_start = strchr(level_start, '{');
                if (!level_start || level_start >= levels_end) break;

                /* Find end of this level */
                int brace_depth = 0;
                const char *level_end = level_start;
                do {
                    if (*level_end == '{') brace_depth++;
                    if (*level_end == '}') brace_depth--;
                    level_end++;
                } while (brace_depth > 0 && *level_end);

                /* Parse params from this level */
                parse_level_params(level_start, out_params, &param_count, max_params);

                level_start = level_end;
            }
        }
    }

    /* A KEY DECLARED ON SEVERAL LEVELS KEEPS ITS FIRST DECLARATION.
     *
     * This was a fatal "duplicate" that discarded the WHOLE hierarchy, and it
     * fired on a module doing exactly what the contract asks: dr32 lists its
     * pad selector (`ui_current_pad`) and its `link` switch on each of its
     * three pad levels, because each page shows them. The -1 dropped every
     * inline definition and the chain fell back to `chain_params` -- `kit` and
     * `master` -- so not one pad parameter could be automated, modulated or
     * typed ("unknown_param"). Keeping the first is what the UI does too. */
    int kept = 0;
    for (int i = 0; i < param_count; i++) {
        int dup = 0;
        for (int j = 0; j < kept && !dup; j++)
            dup = (strcmp(out_params[j].key, out_params[i].key) == 0);
        if (dup) continue;
        if (kept != i) memcpy(&out_params[kept], &out_params[i], sizeof(out_params[0]));
        kept++;
    }

    return kept;
}

/* Append the chain_params entries the hierarchy did not declare. Through the
 * same brace-aware parser the hierarchy uses: the flat legacy loop ends an
 * object at its first '}', so an entry carrying nested objects (dr32's `kit`
 * with its browser hooks) came out typed FLOAT and its hooks' keys became
 * phantom parameters. Only the types C models are taken -- a filepath is not a
 * knob. Anything past MAX_CHAIN_PARAMS is dropped with a log line. */
static void merge_chain_params(const char *json, chain_param_info_t *params, int *count)
{
    const char *cp = strstr(json, "\"chain_params\"");
    const char *a = cp ? strchr(cp, '[') : NULL;
    if (!a) return;
    const int declared = *count;
    int dropped = 0;
    const char *p = a + 1;
    int depth = 0, in_str = 0;
    const char *obj = NULL;
    for (; *p; p++) {
        if (in_str) { if (*p == '\\' && p[1]) p++; else if (*p == '"') in_str = 0; continue; }
        if (*p == '"') { in_str = 1; continue; }
        if (*p == ']' && depth == 0) break;
        if (*p == '{') { if (depth++ == 0) obj = p; continue; }
        if (*p != '}' || --depth != 0 || !obj) continue;
        const char *end = p + 1;
        const char *tp = bounded_strstr(obj, end, "\"type\"");
        const char *tv = tp ? strchr(tp + 6, '"') : NULL;
        if (!tv || tv >= end) continue;
        tv++;
        if (strncmp(tv, "float\"", 6) && strncmp(tv, "int\"", 4) && strncmp(tv, "enum\"", 5)) continue;
        chain_param_info_t tmp;
        if (parse_param_object(obj, &tmp) != 0 || !tmp.key[0]) continue;
        int known = 0;
        for (int k = 0; k < declared && !known; k++) known = !strcmp(params[k].key, tmp.key);
        if (known) continue;
        if (*count >= MAX_CHAIN_PARAMS) { dropped++; continue; }
        memcpy(&params[(*count)++], &tmp, sizeof tmp);
    }
    if (dropped) {
        char msg[128];
        snprintf(msg, sizeof msg, "chain_params merge: %d param(s) past the %d-entry table were dropped",
                 dropped, MAX_CHAIN_PARAMS);
        chain_log(msg);
    }
}

/*
 * Parse parameter definitions from module.json.
 * First tries ui_hierarchy (new format), falls back to chain_params (legacy).
 */
int parse_chain_params(const char *module_path, chain_param_info_t *params, int *count) {
    char json_path[MAX_PATH_LEN];
    snprintf(json_path, sizeof(json_path), "%s/module.json", module_path);

    FILE *f = fopen(json_path, "r");
    if (!f) return -1;

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (size <= 0 || size > 65536) {
        fclose(f);
        return -1;
    }

    char *json = malloc(size + 1);
    if (!json) {
        fclose(f);
        return -1;
    }

    { size_t nr = fread(json, 1, size, f); json[nr] = '\0'; }
    fclose(f);

    /* Try ui_hierarchy first */
    const char *hierarchy = strstr(json, "\"ui_hierarchy\"");
    if (hierarchy) {
        *count = parse_hierarchy_params(json, params, MAX_CHAIN_PARAMS);
        char log_msg[256];
        snprintf(log_msg, sizeof(log_msg), "Parsed ui_hierarchy params: count=%d", *count);
        chain_log(log_msg);
        for (int i = 0; i < *count && i < 10; i++) {
            snprintf(log_msg, sizeof(log_msg), "  Param[%d]: key=%s, name=%s, type=%d",
                     i, params[i].key, params[i].name, params[i].type);
            chain_log(log_msg);
        }
        if (*count < 0) *count = 0;
        /* AND chain_params IS MERGED IN, not skipped: a module may declare
         * its rack in the hierarchy and its globals (dr32's `kit`, `master`)
         * only in chain_params. A key both declare keeps the hierarchy's. */
    } else {
        *count = 0;
    }
    const int declared = *count;
    if (declared > 0) {
        merge_chain_params(json, params, count);
        free(json);
        return 0;
    }

    /* Find chain_params array */
    const char *chain_params_str = strstr(json, "\"chain_params\"");
    if (!chain_params_str) {
        free(json);
        return 0;  /* No params is OK */
    }

    const char *arr_start = strchr(chain_params_str, '[');
    if (!arr_start) {
        free(json);
        return 0;
    }

    /* Find matching ] */
    int depth = 1;
    const char *arr_end = arr_start + 1;
    while (*arr_end && depth > 0) {
        if (*arr_end == '[') depth++;
        else if (*arr_end == ']') depth--;
        arr_end++;
    }

    /* Parse each parameter object (legacy chain_params format) */
    const char *pos = arr_start + 1;
    while (pos < arr_end && *count < MAX_CHAIN_PARAMS) {
        const char *obj_start = strchr(pos, '{');
        if (!obj_start || obj_start >= arr_end) break;

        const char *obj_end = strchr(obj_start, '}');
        if (!obj_end || obj_end >= arr_end) break;

        chain_param_info_t *p = &params[*count];
        memset(p, 0, sizeof(*p));
        p->type = KNOB_TYPE_FLOAT;  /* Default */
        p->min_val = 0.0f;
        p->max_val = 1.0f;

        /* Parse key - look for "key": to find field, not value */
        const char *key_pos = strstr(obj_start, "\"key\":");
        if (key_pos && key_pos < obj_end) {
            const char *q1 = strchr(key_pos + 6, '"');
            if (q1 && q1 < obj_end) {
                q1++;
                const char *q2 = strchr(q1, '"');
                if (q2 && q2 < obj_end) {
                    int len = (int)(q2 - q1);
                    if (len > 31) len = 31;
                    strncpy(p->key, q1, len);
                }
            }
        }

        /* Parse name - look for "name": to find field */
        const char *name_pos = strstr(obj_start, "\"name\":");
        if (name_pos && name_pos < obj_end) {
            const char *q1 = strchr(name_pos + 7, '"');
            if (q1 && q1 < obj_end) {
                q1++;
                const char *q2 = strchr(q1, '"');
                if (q2 && q2 < obj_end) {
                    int len = (int)(q2 - q1);
                    if (len > 31) len = 31;
                    strncpy(p->name, q1, len);
                }
            }
        }

        /* Parse type - look for "type": to find field, not value */
        const char *type_pos = strstr(obj_start, "\"type\":");
        if (type_pos && type_pos < obj_end) {
            const char *q1 = strchr(type_pos + 7, '"');
            if (q1 && q1 < obj_end) {
                q1++;
                if (strncmp(q1, "int", 3) == 0) {
                    p->type = KNOB_TYPE_INT;
                    p->max_val = 9999.0f;  /* Default for int */
                } else if (strncmp(q1, "enum", 4) == 0) {
                    p->type = KNOB_TYPE_ENUM;
                }
            }
        }

        /* Parse options (for enum type) */
        const char *options_pos = strstr(obj_start, "\"options\":");
        if (options_pos && options_pos < obj_end) {
            const char *arr_start2 = strchr(options_pos, '[');
            if (arr_start2 && arr_start2 < obj_end) {
                const char *arr_end2 = strchr(arr_start2, ']');
                if (arr_end2 && arr_end2 < obj_end) {
                    const char *opt_pos = arr_start2 + 1;
                    while (opt_pos < arr_end2 && p->option_count < MAX_ENUM_OPTIONS) {
                        const char *oq1 = strchr(opt_pos, '"');
                        if (!oq1 || oq1 >= arr_end2) break;
                        oq1++;
                        const char *oq2 = strchr(oq1, '"');
                        if (!oq2 || oq2 >= arr_end2) break;
                        int olen = (int)(oq2 - oq1);
                        if (olen > 31) olen = 31;
                        strncpy(p->options[p->option_count], oq1, olen);
                        p->options[p->option_count][olen] = '\0';
                        p->option_count++;
                        opt_pos = oq2 + 1;
                    }
                }
            }
        }

        /* Parse min */
        const char *min_pos = strstr(obj_start, "\"min\":");
        if (min_pos && min_pos < obj_end) {
            const char *colon = strchr(min_pos, ':');
            if (colon && colon < obj_end) {
                p->min_val = (float)atof(colon + 1);
            }
        }

        /* Parse max - look for "max": but not "max_param": */
        const char *max_pos = strstr(obj_start, "\"max\":");
        if (max_pos && max_pos < obj_end) {
            const char *colon = strchr(max_pos, ':');
            if (colon && colon < obj_end) {
                p->max_val = (float)atof(colon + 1);
            }
        }

        /* Parse max_param. UNIMPLEMENTED — see the note at the other parse
         * site; recorded for diagnostics only, and it must NOT touch max_val. */
        const char *max_param_pos = strstr(obj_start, "\"max_param\":");
        if (max_param_pos && max_param_pos < obj_end) {
            const char *q1 = strchr(max_param_pos + 12, '"');
            if (q1 && q1 < obj_end) {
                q1++;
                const char *q2 = strchr(q1, '"');
                if (q2 && q2 < obj_end) {
                    int len = (int)(q2 - q1);
                    if (len > 31) len = 31;
                    strncpy(p->max_param, q1, len);
                }
            }
        }

        /* Parse default */
        const char *def_pos = strstr(obj_start, "\"default\":");
        if (def_pos && def_pos < obj_end) {
            const char *colon = strchr(def_pos, ':');
            if (colon && colon < obj_end) {
                p->default_val = (float)atof(colon + 1);
            }
        }

        int known = 0;
        for (int k = 0; k < declared && !known; k++)
            known = (strcmp(params[k].key, p->key) == 0);
        if (p->key[0] && !known) {
            (*count)++;
        }

        pos = obj_end + 1;
    }

    free(json);
    return 0;
}

/* Parse ui_hierarchy object from module.json and cache it as raw JSON. */
int parse_ui_hierarchy_cache(const char *module_path, char *out, int out_len) {
    char json_path[MAX_PATH_LEN];
    if (!module_path || !out || out_len < 2) return -1;

    out[0] = '\0';
    snprintf(json_path, sizeof(json_path), "%s/module.json", module_path);

    FILE *f = fopen(json_path, "r");
    if (!f) return -1;

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size >= 65536) {
        fclose(f);
        return -1;
    }

    char *json = malloc(size + 1);
    if (!json) {
        fclose(f);
        return -1;
    }

    { size_t nr = fread(json, 1, size, f); json[nr] = '\0'; }
    fclose(f);

    int rc = -1;
    const char *hier_start = strstr(json, "\"ui_hierarchy\"");
    if (hier_start) {
        const char *obj_start = strchr(hier_start, '{');
        if (obj_start) {
            int depth = 1;
            const char *obj_end = obj_start + 1;
            while (*obj_end && depth > 0) {
                if (*obj_end == '{') depth++;
                else if (*obj_end == '}') depth--;
                obj_end++;
            }
            int len = (int)(obj_end - obj_start);
            if (depth == 0 && len > 0 && len < out_len) {
                memcpy(out, obj_start, (size_t)len);
                out[len] = '\0';
                rc = len;
            }
        }
    }

    free(json);
    return rc;
}

/*
 * Parse a runtime chain_params JSON array (as returned by plugin get_param).
 * Returns parsed count on success (including 0), or -1 on malformed input.
 */
int parse_chain_params_array_json(const char *json_array, chain_param_info_t *params, int max_params) {
    if (!json_array || !params || max_params <= 0) return -1;

    const char *arr_start = strchr(json_array, '[');
    if (!arr_start) return -1;

    int depth = 1;
    const char *arr_end = arr_start + 1;
    while (*arr_end && depth > 0) {
        if (*arr_end == '[') depth++;
        else if (*arr_end == ']') depth--;
        arr_end++;
    }
    if (depth != 0) return -1;

    int count = 0;
    const char *pos = arr_start + 1;
    while (pos < arr_end && count < max_params) {
        const char *obj_start = strchr(pos, '{');
        if (!obj_start || obj_start >= arr_end) break;

        int obj_depth = 0;
        const char *obj_end = obj_start;
        do {
            if (*obj_end == '{') obj_depth++;
            else if (*obj_end == '}') obj_depth--;
            obj_end++;
        } while (obj_end < arr_end && obj_depth > 0);

        if (obj_depth != 0) break;

        chain_param_info_t parsed;
        if (parse_param_object(obj_start, &parsed) == 0) {
            params[count++] = parsed;
        }

        pos = obj_end;
    }

    return count;
}

/* Look up parameter info by key in a param list */
chain_param_info_t *find_param_info(chain_param_info_t *params, int count, const char *key) {
    for (int i = 0; i < count; i++) {
        if (strcmp(params[i].key, key) == 0) {
            return &params[i];
        }
    }
    return NULL;
}

/*
 * Look up param metadata from a knob/modulation target string
 * ("synth", "fx1".."fxN", "midi_fx1".."midi_fxN").
 *
 * Indexed, not enumerated: this used to stop at fx3/midi_fx2, which is how a
 * five-FX chain got a target it could route but not modulate. The bound is
 * MAX_AUDIO_FX / MAX_MIDI_FX so the next cap bump needs no edit here.
 */
chain_param_info_t *knob_find_param(chain_instance_t *inst, const char *target, const char *param) {
    if (!inst || !target) return NULL;
    if (strcmp(target, "synth") == 0)
        return find_param_info(inst->synth_params, inst->synth_param_count, param);

    int fx = chain_fx_index_from_id(target, "fx", MAX_AUDIO_FX);
    if (fx >= 0) {
        if (fx >= inst->fx_count) return NULL;
        return find_param_info(inst->fx_params[fx], inst->fx_param_counts[fx], param);
    }

    int mfx = chain_fx_index_from_id(target, "midi_fx", MAX_MIDI_FX);
    if (mfx >= 0) {
        if (mfx >= inst->midi_fx_count) return NULL;
        return find_param_info(inst->midi_fx_params[mfx], inst->midi_fx_param_counts[mfx], param);
    }

    return NULL;
}

/* Forward a formatted value string to the plugin identified by target. */
void knob_forward_value(chain_instance_t *inst, const char *target, const char *param, const char *val_str) {
    if (!inst || !target) return;

    if (strcmp(target, "synth") == 0) {
        if (inst->synth_plugin_v2 && inst->synth_instance && inst->synth_plugin_v2->set_param)
            inst->synth_plugin_v2->set_param(inst->synth_instance, param, val_str);
        return;
    }

    int fx = chain_fx_index_from_id(target, "fx", MAX_AUDIO_FX);
    if (fx >= 0) {
        if (fx >= inst->fx_count) return;
        if (inst->fx_is_v2[fx] && inst->fx_plugins_v2[fx] && inst->fx_instances[fx] &&
            inst->fx_plugins_v2[fx]->set_param)
            inst->fx_plugins_v2[fx]->set_param(inst->fx_instances[fx], param, val_str);
        return;
    }

    int mfx = chain_fx_index_from_id(target, "midi_fx", MAX_MIDI_FX);
    if (mfx >= 0) {
        if (mfx >= inst->midi_fx_count) return;
        if (inst->midi_fx_plugins[mfx] && inst->midi_fx_instances[mfx] &&
            inst->midi_fx_plugins[mfx]->set_param)
            inst->midi_fx_plugins[mfx]->set_param(inst->midi_fx_instances[mfx], param, val_str);
        return;
    }
}


/* ---- Chain-knob CC out ---------------------------------------------------
 *
 * The input half has shipped for a long time: CC 102-109 on a slot's receive
 * channel drive that slot's eight chain knobs (see chain_midi.c). Nothing went
 * the other way, so a motorised control surface went stale the moment a value
 * changed anywhere else — the Move's own encoder, or a patch load — and the
 * next touch of a knob jumped the parameter to wherever the stale knob sat.
 *
 * Opt-in per patch via knob_cc_out, off by default: a slot that is not driving
 * a control surface has no business adding eight CC streams to the external
 * port, where they would land on whatever else is plugged in.
 *
 * REALTIME: reached from set_param, on_midi and patch load, all of which ARE
 * the SPI callback. No allocation, no I/O, no locks — midi_send_external is a
 * lock-free ring enqueue that drops on full.
 */

/* Inverse of the inbound scaling in chain_midi.c. Returns -1 when the range is
 * degenerate or dynamic (max_val < 0), where there is no meaningful 0-127. */
static int knob_value_to_cc(float val, const chain_param_info_t *pinfo) {
    if (!pinfo) return -1;
    float span = pinfo->max_val - pinfo->min_val;
    if (!(span > 0.0f)) return -1;
    int cc_val = (int)(((val - pinfo->min_val) / span) * 127.0f + 0.5f);
    if (cc_val < 0) cc_val = 0;
    if (cc_val > 127) cc_val = 127;
    return cc_val;
}

void knob_emit_cc_out(chain_instance_t *inst, int idx) {
    if (!inst || !inst->knob_cc_out) return;
    if (idx < 0 || idx >= inst->knob_mapping_count) return;
    if (!inst->host || !inst->host->midi_send_external) return;

    knob_mapping_t *km = &inst->knob_mappings[idx];
    int knob = km->cc - KNOB_CC_START;              /* 0-7 */
    if (knob < 0 || knob > (KNOB_CC_END - KNOB_CC_START)) return;

    /* Answer on the channel the slot listens on, so in and out are symmetric.
     * -1 (All) gives us no channel to answer on and -2 means the instance is
     * not slot-registered (master FX); emit nothing rather than guess. */
    if (!inst->host->slot_recv_channel) return;
    int recv_ch = inst->host->slot_recv_channel((void *)inst);
    if (recv_ch < 0 || recv_ch > 15) return;

    chain_param_info_t *pinfo = knob_find_param(inst, km->target, km->param);
    int cc_val = knob_value_to_cc(km->current_value, pinfo);
    if (cc_val < 0) return;
    if (cc_val == km->last_cc_out) return;          /* change detection at CC resolution */

    /* USB-MIDI: cable 2 (external), CIN 0x0B (CC). */
    const uint8_t msg[4] = {
        (uint8_t)((2 << 4) | 0x0B),
        (uint8_t)(0xB0 | (uint8_t)recv_ch),
        (uint8_t)(KNOB_ABS_CC_START + knob),
        (uint8_t)cc_val
    };

    /* Record what the controller knows ONLY if it actually went out. The ring
     * drops-newest when full, and it shares the 20-slot-per-block mailbox
     * budget with LEDs, sequencer notes and JACK MIDI, so a drop under load is
     * expected rather than exceptional. Recording a dropped value would leave
     * last_cc_out claiming the controller is up to date; if the knob then
     * stopped moving, its motor would stay wrong indefinitely — the exact
     * staleness this feature exists to remove. Leaving it unrecorded makes the
     * next emit for this knob retry, so a drop self-heals. */
    if (inst->host->midi_send_external(msg, 4) > 0) {
        km->last_cc_out = cc_val;
    }
}

void knob_emit_cc_out_all(chain_instance_t *inst) {
    if (!inst || !inst->knob_cc_out) return;
    for (int i = 0; i < inst->knob_mapping_count; i++) {
        /* Force a send even when the quantised value is unchanged: after a
         * patch load the controller's motors reflect the previous patch, so
         * "same as last time we spoke" says nothing about where they sit. */
        inst->knob_mappings[i].last_cc_out = -1;
        knob_emit_cc_out(inst, i);
    }
}


float dsp_value_to_float(const char *val_str, chain_param_info_t *pinfo, float fallback) {
    char *endptr;
    float v = strtof(val_str, &endptr);
    if (endptr != val_str) {
        return v;  /* Parsed a number */
    }
    /* Non-numeric — try enum option lookup */
    if (pinfo && pinfo->type == KNOB_TYPE_ENUM) {
        for (int j = 0; j < pinfo->option_count; j++) {
            if (strcmp(val_str, pinfo->options[j]) == 0) {
                return (float)j;
            }
        }
    }
    return fallback;
}

/*
 * Refresh target parameter metadata from runtime plugin chain_params.
 * This allows modulation to resolve dynamic params that are not declared in
 * static module.json metadata.
 */

static int chain_param_key_matches(const char *requested_key, const char *meta_key) {
    if (!requested_key || !meta_key) return 0;
    if (strcmp(requested_key, meta_key) == 0) return 1;

    size_t req_len = strlen(requested_key);
    size_t meta_len = strlen(meta_key);
    if (req_len <= meta_len + 1) return 0;

    const char *suffix = requested_key + (req_len - meta_len);
    if (strcmp(suffix, meta_key) != 0) return 0;
    if (*(suffix - 1) != '_') return 0;

    /* Require strict "..._<index>_<meta_key>" shape for suffix fallback. */
    const char *idx_end = suffix - 1;  /* underscore before suffix */
    const char *idx_start = idx_end;
    while (idx_start > requested_key && *(idx_start - 1) != '_') {
        idx_start--;
    }
    if (idx_start <= requested_key || *(idx_start - 1) != '_') return 0;
    if (idx_start >= idx_end) return 0;

    for (const char *p = idx_start; p < idx_end; p++) {
        if (!isdigit((unsigned char)*p)) {
            return 0;
        }
    }

    return 1;
}

/* ---- CHILD KEY TEMPLATES (child_key.mjs, in C) ------------------------ */

static const char *json_field_in(const char *lo, const char *hi, const char *name)
{
    char pat[48];
    snprintf(pat, sizeof pat, "\"%s\"", name);
    const char *at = bounded_strstr(lo, hi, pat);
    if (!at) return NULL;
    at = strchr(at + strlen(pat), ':');
    if (!at || at >= hi) return NULL;
    at++;
    while (at < hi && (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r')) at++;
    return at < hi ? at : NULL;
}

static int json_int_in(const char *lo, const char *hi, const char *name, int dflt)
{
    const char *v = json_field_in(lo, hi, name);
    return (v && (isdigit((unsigned char)*v) || *v == '-')) ? atoi(v) : dflt;
}

static int json_str_in(const char *lo, const char *hi, const char *name, char *out, int cap)
{
    const char *v = json_field_in(lo, hi, name);
    if (!v || *v != '"') return 0;
    const char *e = memchr(v + 1, '"', (size_t)(hi - v - 1));
    if (!e || e - (v + 1) >= cap) return 0;
    memcpy(out, v + 1, (size_t)(e - (v + 1)));
    out[e - (v + 1)] = '\0';
    return 1;
}

/* Every level of ui_hierarchy.levels that is a rack of instances. The brace
 * walk skips strings, since a template itself carries `{index}`. */
int parse_child_templates_json(const char *json, chain_child_tmpl_t *out, int max)
{
    if (!json || !out || max <= 0) return 0;
    const char *h = strstr(json, "\"ui_hierarchy\"");
    const char *lv = h ? strstr(h, "\"levels\"") : NULL;
    const char *p = lv ? strchr(lv, '{') : NULL;
    if (!p) return 0;
    int n = 0, depth = 0, in_str = 0;
    const char *level = NULL;
    for (; *p; p++) {
        if (in_str) { if (*p == '\\' && p[1]) p++; else if (*p == '"') in_str = 0; continue; }
        if (*p == '"') { in_str = 1; continue; }
        if (*p == '{') { if (++depth == 2) level = p; }
        else if (*p == '}') {
            if (depth == 2 && level && n < max) {
                const char *hi = p + 1;
                chain_child_tmpl_t t;
                memset(&t, 0, sizeof t);
                t.count = json_int_in(level, hi, "child_count", 0);
                char prefix[40] = "";
                const int has_tmpl = json_str_in(level, hi, "child_key_template", t.tmpl, sizeof t.tmpl);
                const int has_pfx = json_str_in(level, hi, "child_prefix", prefix, sizeof prefix);
                /* An EMPTY prefix is not a rack -- child_key.mjs treats "" as
                 * absent, and `{index}_{key}` would claim every "3_x" key. */
                if (t.count > 0 && ((has_tmpl && t.tmpl[0]) || (has_pfx && prefix[0]))) {
                    if (!has_tmpl) snprintf(t.tmpl, sizeof t.tmpl, "%s{index}_{key}", prefix);
                    t.base = json_int_in(level, hi, "child_index_base", 0);
                    t.digits = json_int_in(level, hi, "child_index_digits", 0);
                    int dup = 0;          /* dr32's three pad levels share one template */
                    for (int k = 0; k < n && !dup; k++)
                        dup = !strcmp(out[k].tmpl, t.tmpl) && out[k].base == t.base &&
                              out[k].count == t.count && out[k].digits == t.digits;
                    if (!dup) out[n++] = t;
                }
            }
            if (--depth == 0) break;
        }
    }
    return n;
}

int parse_child_templates(const char *module_path, chain_child_tmpl_t *out, int max)
{
    char path[MAX_PATH_LEN];
    snprintf(path, sizeof path, "%s/module.json", module_path);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 262144) { fclose(f); return 0; }
    char *json = malloc((size_t)size + 1);
    if (!json) { fclose(f); return 0; }
    size_t nr = fread(json, 1, (size_t)size, f);
    json[nr] = '\0';
    fclose(f);
    int n = parse_child_templates_json(json, out, max);
    free(json);
    return n;
}

/* Match `key` against a template: literal text, `{index}` = one or more
 * digits, `{key}` = one or more characters. Backtracking, so either order and
 * any separators work. */
static int tmpl_match(const char *t, const char *k, const char **idx, int *idx_len,
                      const char **bk, int *bk_len)
{
    if (!*t) return !*k;
    if (!strncmp(t, "{index}", 7)) {
        /* LONGEST run first: with no separator after it (`p{index}{key}`),
         * the shortest would hand the index's own digits to the key. */
        int n = 0;
        while (isdigit((unsigned char)k[n])) n++;
        for (; n > 0; n--)
            if (tmpl_match(t + 7, k + n, idx, idx_len, bk, bk_len)) { *idx = k; *idx_len = n; return 1; }
        return 0;
    }
    if (!strncmp(t, "{key}", 5)) {
        for (int n = 1; k[n - 1]; n++)
            if (tmpl_match(t + 5, k + n, idx, idx_len, bk, bk_len)) { *bk = k; *bk_len = n; return 1; }
        return 0;
    }
    return *t == *k && tmpl_match(t + 1, k + 1, idx, idx_len, bk, bk_len);
}

/* 1 and the base key if `key` is some child instance's parameter. */
int chain_child_key_base(const chain_child_tmpl_t *t, int n, const char *key, char *base, int base_len)
{
    if (!t || !key || !base || base_len <= 0) return 0;
    for (int i = 0; i < n; i++) {
        const char *ix = NULL, *bk = NULL;
        int il = 0, bl = 0;
        if (!tmpl_match(t[i].tmpl, key, &ix, &il, &bk, &bl) || !ix || !bk) continue;
        if (t[i].digits > 0 && il != t[i].digits) continue;
        const int inst = atoi(ix) - t[i].base;         /* in range, or not an instance */
        if (inst < 0 || inst >= t[i].count || bl >= base_len) continue;
        memcpy(base, bk, (size_t)bl);
        base[bl] = '\0';
        return 1;
    }
    return 0;
}

static uint32_t key_hash(const char *k)
{
    uint32_t h = 2166136261u;
    while (*k) { h ^= (uint8_t)*k++; h *= 16777619u; }
    return h;
}

/* The resolved-alias fast path, checked BEFORE the full scan: a templated key
 * never matches the scan, so putting the cache behind it paid O(N) per lane
 * per block for nothing. The base is re-checked by hash, so a table replaced
 * underneath (a reload, the runtime chain_params refresh) re-resolves. */
static chain_param_info_t *child_alias(chain_child_keys_t *ck, chain_param_info_t *params,
                                       int count, const char *key)
{
    if (!ck || !params || !ck->ntmpl) return NULL;
    for (int i = 0; i < ck->nalias; i++) {
        if (strcmp(ck->alias[i].key, key) != 0) continue;
        const int x = ck->alias[i].idx;
        if (x < count && key_hash(params[x].key) == ck->alias[i].base_hash) return &params[x];
        ck->alias[i] = ck->alias[--ck->nalias];       /* the table moved: resolve again */
        return NULL;
    }
    return NULL;
}

/* A key naming one instance of a declared rack: the base key's metadata,
 * resolved through the position's templates and remembered. */
static chain_param_info_t *child_param(chain_child_keys_t *ck, chain_param_info_t *params,
                                       int count, const char *key)
{
    if (!ck || !params || !ck->ntmpl) return NULL;
    char base[48];
    if (!chain_child_key_base(ck->tmpl, ck->ntmpl, key, base, sizeof base)) return NULL;
    for (int i = 0; i < count; i++) {
        if (strcmp(params[i].key, base) != 0) continue;
        if (strlen(key) < sizeof ck->alias[0].key) {
            int a;
            if (ck->nalias < CHAIN_PARAM_ALIAS_MAX) a = ck->nalias++;
            else { a = ck->next_evict; ck->next_evict = (a + 1) % CHAIN_PARAM_ALIAS_MAX; }
            snprintf(ck->alias[a].key, sizeof ck->alias[a].key, "%s", key);
            ck->alias[a].base_hash = key_hash(base);
            ck->alias[a].idx = i;
        }
        return &params[i];
    }
    return NULL;
}

/* At every module load (NULL path: none): the position's rack templates, and
 * a cold alias cache. */
void chain_child_keys_load(chain_child_keys_t *ck, const char *module_path)
{
    if (!ck) return;
    ck->ntmpl = module_path ? parse_child_templates(module_path, ck->tmpl, CHAIN_CHILD_TMPL_MAX) : 0;
    ck->nalias = 0;
    ck->next_evict = 0;
}

/*
 * Find parameter metadata by target and key.
 */
/* The refresh state for a target's parameter table, or NULL for a target
 * that has none. */
chain_param_refresh_t *chain_param_refresh_state(chain_instance_t *inst, const char *target) {
    if (!inst || !target) return NULL;
    if (strcmp(target, "synth") == 0) return &inst->mod_param_refresh_synth;
    if (strncmp(target, "midi_fx", 7) == 0) {
        int slot = target[7] ? atoi(target + 7) - 1 : 0;
        return (slot >= 0 && slot < MAX_MIDI_FX) ? &inst->mod_param_refresh_midi_fx[slot] : NULL;
    }
    if (strncmp(target, "fx", 2) == 0) {
        int slot = atoi(target + 2) - 1;
        return (slot >= 0 && slot < MAX_AUDIO_FX) ? &inst->mod_param_refresh_fx[slot] : NULL;
    }
    return NULL;
}

chain_param_info_t* find_param_by_key(chain_instance_t *inst, const char *target, const char *key) {
    if (!inst || !target || !key || !key[0]) return NULL;

    if (strcmp(target, "synth") == 0) {
        chain_param_info_t *hit = child_alias(&inst->synth_child_keys, inst->synth_params,
                                              inst->synth_param_count, key);
        if (hit) return hit;
        for (int i = 0; i < inst->synth_param_count; i++) {
            if (chain_param_key_matches(key, inst->synth_params[i].key)) {
                return &inst->synth_params[i];
            }
        }
        chain_param_info_t *child = child_param(&inst->synth_child_keys, inst->synth_params,
                                                inst->synth_param_count, key);
        if (child) return child;
    } else if (strncmp(target, "fx", 2) == 0) {
        int fx_slot = atoi(target + 2) - 1;
        if (fx_slot >= 0 && fx_slot < MAX_AUDIO_FX) {
            chain_param_info_t *hit = child_alias(&inst->fx_child_keys[fx_slot], inst->fx_params[fx_slot],
                                                  inst->fx_param_counts[fx_slot], key);
            if (hit) return hit;
            for (int i = 0; i < inst->fx_param_counts[fx_slot]; i++) {
                if (chain_param_key_matches(key, inst->fx_params[fx_slot][i].key)) {
                    return &inst->fx_params[fx_slot][i];
                }
            }
            chain_param_info_t *child = child_param(&inst->fx_child_keys[fx_slot], inst->fx_params[fx_slot],
                                                    inst->fx_param_counts[fx_slot], key);
            if (child) return child;
        }
    } else if (strncmp(target, "midi_fx", 7) == 0) {
        int midi_fx_slot = 0;  /* Default to slot 0 */
        if (target[7] != '\0') {
            /* Parse midi_fx1, midi_fx2, etc. */
            midi_fx_slot = atoi(target + 7) - 1;
        }
        if (midi_fx_slot >= 0 && midi_fx_slot < MAX_MIDI_FX) {
            chain_param_info_t *hit = child_alias(&inst->midi_fx_child_keys[midi_fx_slot],
                                                  inst->midi_fx_params[midi_fx_slot],
                                                  inst->midi_fx_param_counts[midi_fx_slot], key);
            if (hit) return hit;
            for (int i = 0; i < inst->midi_fx_param_counts[midi_fx_slot]; i++) {
                if (chain_param_key_matches(key, inst->midi_fx_params[midi_fx_slot][i].key)) {
                    return &inst->midi_fx_params[midi_fx_slot][i];
                }
            }
            chain_param_info_t *child = child_param(&inst->midi_fx_child_keys[midi_fx_slot],
                                                    inst->midi_fx_params[midi_fx_slot],
                                                    inst->midi_fx_param_counts[midi_fx_slot], key);
            if (child) return child;
        }
    }

    /* Static metadata missed. Retry with runtime chain_params refresh, throttled
     * to avoid re-parsing dynamic params every tick when a mapping is stale.
     * The refresh itself skips the parse when the module's answer is unchanged
     * (#711), so a key the table cannot hold costs a get_param and a hash, not
     * a re-parse. */
    uint64_t now_ms = get_time_ms();
    chain_param_refresh_t *rs = chain_param_refresh_state(inst, target);
    if (!rs) return NULL;
    if (rs->last_ms > 0 && (now_ms - rs->last_ms) < MOD_PARAM_CACHE_REFRESH_MS) {
        return NULL;
    }
    rs->last_ms = now_ms;

    if (chain_mod_refresh_target_param_cache(inst, target) <= 0) {
        return NULL;
    }

    if (strcmp(target, "synth") == 0) {
        for (int i = 0; i < inst->synth_param_count; i++) {
            if (chain_param_key_matches(key, inst->synth_params[i].key)) {
                return &inst->synth_params[i];
            }
        }
    } else if (strncmp(target, "fx", 2) == 0) {
        int fx_slot = atoi(target + 2) - 1;
        if (fx_slot >= 0 && fx_slot < MAX_AUDIO_FX) {
            for (int i = 0; i < inst->fx_param_counts[fx_slot]; i++) {
                if (chain_param_key_matches(key, inst->fx_params[fx_slot][i].key)) {
                    return &inst->fx_params[fx_slot][i];
                }
            }
        }
    } else if (strncmp(target, "midi_fx", 7) == 0) {
        int midi_fx_slot = 0;
        if (target[7] != '\0') {
            midi_fx_slot = atoi(target + 7) - 1;
        }
        if (midi_fx_slot >= 0 && midi_fx_slot < MAX_MIDI_FX) {
            for (int i = 0; i < inst->midi_fx_param_counts[midi_fx_slot]; i++) {
                if (chain_param_key_matches(key, inst->midi_fx_params[midi_fx_slot][i].key)) {
                    return &inst->midi_fx_params[midi_fx_slot][i];
                }
            }
        }
    }

    return NULL;
}

/* V2 get_param handler */


/*
 * Render a parsed parameter table as the chain_params JSON array.
 *
 * Same shape the synth / fx / midi_fx routes in chain_host.c emit inline. It
 * exists so chain_bus.c does not become a fourth copy; the existing three are
 * left as they are, because folding them in would edit three live read paths
 * for no behaviour change.
 *
 * TRUNCATES AT AN ENTRY BOUNDARY and still closes its bracket, so an
 * over-large table produces a short array rather than JSON that will not parse.
 * Answers the number of bytes written.
 *
 * That is enforced, not hoped for. snprintf answers the length it WOULD have
 * written, so accumulating its return unchecked walks `offset` past buf_len —
 * and the closing "]" then passes a negative int as a size_t and a pointer past
 * the end of the buffer. One entry can be large enough to do it on its own
 * (63-byte key + 63-byte name + MAX_ENUM_OPTIONS * 32 of options + unit +
 * display_format), so a per-entry headroom check cannot stand in for it. Each
 * write is therefore checked, and an entry that does not fit ROLLS THE OFFSET
 * BACK to where that entry began — which is what makes "at an entry boundary"
 * a fact rather than a hope.
 *
 * The three copies named above still have the old unchecked shape and the same
 * latent underflow. Fix them WITH this pattern if you ever touch them.
 */
int chain_params_emit_json(const chain_param_info_t *params, int count,
                           char *buf, int buf_len)
{
    if (!params || !buf || buf_len < 3 || count <= 0) return -1;
    int offset = 0;
    int entry_start = 0;

    /* Reserve one byte for the closing "]": every EMIT below must leave room
     * for it, so the close needs no bounds check of its own. */
#define EMIT(...) do { \
        int n_ = snprintf(buf + offset, (size_t)(buf_len - offset), __VA_ARGS__); \
        if (n_ < 0 || n_ >= buf_len - offset - 1) { offset = entry_start; goto close; } \
        offset += n_; \
    } while (0)

    EMIT("[");
    for (int i = 0; i < count; i++) {
        const chain_param_info_t *p = &params[i];
        entry_start = offset;
        if (i > 0) EMIT(",");
        const char *type_str = (p->type == KNOB_TYPE_INT) ? "int" :
                               (p->type == KNOB_TYPE_ENUM) ? "enum" : "float";
        EMIT("{\"key\":\"%s\",\"name\":\"%s\",\"type\":\"%s\",\"min\":%g,\"max\":%g",
             p->key, p->name[0] ? p->name : p->key, type_str, p->min_val, p->max_val);
        if (p->type == KNOB_TYPE_ENUM && p->option_count > 0) {
            EMIT(",\"options\":[");
            for (int j = 0; j < p->option_count && j < MAX_ENUM_OPTIONS; j++) {
                if (j > 0) EMIT(",");
                EMIT("\"%s\"", p->options[j]);
            }
            EMIT("]");
        }
        if (p->unit[0])
            EMIT(",\"unit\":\"%s\"", p->unit);
        if (p->display_format[0])
            EMIT(",\"display_format\":\"%s\"", p->display_format);
        EMIT("}");
    }
close:
    /* offset <= buf_len - 2 on every path, by EMIT's reserved byte. */
    buf[offset++] = ']';
    buf[offset] = '\0';
    return offset;
#undef EMIT
}
