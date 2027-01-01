# Host-side unit tests for code that's worth testing standalone, on the
# dev machine, without the Move device or its toolchain.
#
# Currently:
#   - test_midi_inject_writer — exercises the lock-free MPSC helper for
#     the /schwung-midi-inject ring with multi-threaded producers.
#
# Usage: `make -C tests/host test`

CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter -std=c11
INCLUDES = -I../../src/host
LDFLAGS = -lpthread

# Track HEADER dependencies. Several of the units under test are header-only
# (ext_midi_ring.h, fx_midi_filter.h, master_fx_key.h, chain_permute.h), and
# without this the rules below depend on the .c alone — so editing the header
# leaves a stale binary and `make test` reports PASS against the code you just
# changed. CI does a clean build and never saw it; a local mutation check does,
# and silently concluded the mutation was harmless. -MMD emits a .d per target,
# -MP adds phony targets so a DELETED header does not wedge the build.
# -MF names ONE dep file explicitly. Without it, -MMD on a rule with several
# sources asks the compiler to emit several .d files while -o names one output;
# gcc tolerates that, clang refuses ("cannot specify -o when generating multiple
# output files"). CI is gcc, so it went green; the local failure only appears
# once the multi-source targets actually rebuild, which is why it survived the
# commit that introduced it.
DEPFLAGS = -MMD -MP -MF $@.d

# AND TIMESTAMPS LIE ON THIS CHECKOUT, which defeats all of the above.
#
# The repo lives on an ExtFS volume whose mtime resolution is ~1 s, so a file
# edited and rebuilt inside the same second looks UNCHANGED to make and the
# old binary is re-run. The prerequisites are correct and the .d files are
# correct; make simply cannot see the edit.
#
# It matters most for exactly the thing this suite is used for: a mutation
# applied and immediately tested reports PASS, and the honest reading of that
# -- "the test cannot see this defect" -- is wrong. It cost two false
# conclusions in one session, one of which was nearly written into a comment
# as a design fact.
#
# So mutation checking uses `make retest`, which cannot be fooled. Ordinary
# `make test` during development is fine: a human edit and a later build are
# seconds apart.
.PHONY: retest
retest:
	@$(MAKE) --no-print-directory clean
	@$(MAKE) --no-print-directory test

BUILD_DIR = ../../build/tests/host

TARGETS = $(BUILD_DIR)/test_clip_state \
	$(BUILD_DIR)/test_pad_layout \
	$(BUILD_DIR)/test_pad_layout_shim \
	$(BUILD_DIR)/test_surface_live \
	$(BUILD_DIR)/test_audio_live \
	$(BUILD_DIR)/test_move_model \
	$(BUILD_DIR)/test_lane_edit \
	$(BUILD_DIR)/test_undo_timeline \
	$(BUILD_DIR)/test_edit_follow \
	$(BUILD_DIR)/test_move_model_sync \
	$(BUILD_DIR)/test_move_info \
	$(BUILD_DIR)/test_midi_inject_writer \
	$(BUILD_DIR)/test_shadow_midi_out_capacity \
	$(BUILD_DIR)/test_overtake_midi_route \
	$(BUILD_DIR)/test_ext_midi_ring \
	$(BUILD_DIR)/test_ui_midi_out_carry \
	$(BUILD_DIR)/test_ui_midi_out_ring \
	$(BUILD_DIR)/test_overtake_native_led_repaint \
	$(BUILD_DIR)/test_shadow_midi_filter \
	$(BUILD_DIR)/test_cable2_fx_broadcast \
	$(BUILD_DIR)/test_ui_midi_ring_order \
	$(BUILD_DIR)/test_master_filter \
	$(BUILD_DIR)/test_speaker_eq \
	$(BUILD_DIR)/test_json_span \
	$(BUILD_DIR)/test_midi_in_compact \
	$(BUILD_DIR)/test_midi_in_order_times \
	$(BUILD_DIR)/test_rt_thread_audit \
	$(BUILD_DIR)/test_master_fx_slot_routing \
	$(BUILD_DIR)/test_master_fx_saved_state \
	$(BUILD_DIR)/test_json_compact \
	$(BUILD_DIR)/test_master_fx_snapshot \
	$(BUILD_DIR)/test_spi_tally \
	$(BUILD_DIR)/test_display_pull \
	$(BUILD_DIR)/test_align_capture \
	$(BUILD_DIR)/test_host_api_reserved_tail \
	$(BUILD_DIR)/test_ui_flags_layout \
	$(BUILD_DIR)/test_recall_quantize \
	$(BUILD_DIR)/test_step_chance \
	$(BUILD_DIR)/test_native_chance \
	$(BUILD_DIR)/test_step_chance_store \
	$(BUILD_DIR)/test_step_chance_gate \
	$(BUILD_DIR)/test_step_chance_follow \
	$(BUILD_DIR)/test_step_menu \
	$(BUILD_DIR)/test_forward_channel \
	$(BUILD_DIR)/test_metronome_click \
	$(BUILD_DIR)/test_metronome_announce \
	$(BUILD_DIR)/test_mute_follow \
	$(BUILD_DIR)/test_song_abl_mix \
	$(BUILD_DIR)/test_shadow_metronome \
	$(BUILD_DIR)/test_resample_bridge_mode \
	$(BUILD_DIR)/test_link_audio_reorder \
	$(BUILD_DIR)/test_link_move_peer \
	$(BUILD_DIR)/test_la_extra_tracks \
	$(BUILD_DIR)/test_track_window \
	$(BUILD_DIR)/test_outside_solo \
	$(BUILD_DIR)/test_bridge_silence_dither \
	$(BUILD_DIR)/test_sampler_stem_path \
	$(BUILD_DIR)/test_sampler_wav_trim \
	$(BUILD_DIR)/test_perf_snapshot_size \
	$(BUILD_DIR)/test_relative_cc \
	$(BUILD_DIR)/test_link_audio_backlog_trim \
	$(BUILD_DIR)/test_link_audio_conceal \
	$(BUILD_DIR)/test_bus_mix \
	$(BUILD_DIR)/test_bus_route \
	$(BUILD_DIR)/test_send_fx_key \
	$(BUILD_DIR)/test_fx_load_gate \
	$(BUILD_DIR)/test_slot_load_job \
	$(BUILD_DIR)/test_split_voices_parse \
	$(BUILD_DIR)/test_voice_send_source \
	$(BUILD_DIR)/test_me_post_snapshot_fx \
	$(BUILD_DIR)/test_boot_select_core \
	$(BUILD_DIR)/test_chain_idle_tick \
	$(BUILD_DIR)/test_heal_tool_id \
	$(BUILD_DIR)/test_heal_args \
	$(BUILD_DIR)/test_audio_in_restore \
	$(BUILD_DIR)/test_lane_trace \
	$(BUILD_DIR)/test_lane_lookahead \
	$(BUILD_DIR)/test_lane_store \
	$(BUILD_DIR)/test_lane_state_roundtrip \
	$(BUILD_DIR)/test_slot_clip_phase \
	$(BUILD_DIR)/test_send_fx_midi \
	$(BUILD_DIR)/test_rec_arm \
	$(BUILD_DIR)/test_tts_config

# Read the Master FX cap out of the shipped header instead of restating it, so
# the routing test covers whatever range Master FX actually runs with. Raising
# MASTER_FX_SLOTS widens the test automatically; a test that hard-coded 4 would
# go on passing while covering half the slots.
MASTER_FX_SLOTS := $(shell awk '/^\#define MASTER_FX_SLOTS /{print $$3}' ../../src/host/shadow_chain_mgmt.h)
ifeq ($(strip $(MASTER_FX_SLOTS)),)
$(error could not read MASTER_FX_SLOTS from ../../src/host/shadow_chain_mgmt.h)
endif

# perf_snapshot.h restates the slot counts (tests/host/ does not build the chain
# manager). Fail the build if they drift rather than let the CPU page report
# half the Master FX chain.
PERF_MFX_SLOTS := $(shell awk '/^\#define PERF_MASTER_FX_SLOTS /{print $$3}' ../../src/host/perf_snapshot.h)
ifneq ($(strip $(PERF_MFX_SLOTS)),$(strip $(MASTER_FX_SLOTS)))
$(error PERF_MASTER_FX_SLOTS ($(PERF_MFX_SLOTS)) != MASTER_FX_SLOTS ($(MASTER_FX_SLOTS)) - update src/host/perf_snapshot.h)
endif

# The send caps, same reasoning again — but these are DEFINED FROM other names
# (SEND_BUSES from BUS_MIX_SENDS, SEND_FX_SLOTS from MASTER_FX_SLOTS), which is
# the point: one number, one definition. So resolve one hop rather than assume a
# literal, and fail the build if the value is not a number afterwards, instead
# of compiling the test with an empty -D and covering nothing.
SEND_BUSES_RAW := $(shell awk '/^\#define SEND_BUSES /{print $$3}' ../../src/host/shadow_chain_mgmt.h)
SEND_SLOTS_RAW := $(shell awk '/^\#define SEND_FX_SLOTS /{print $$3}' ../../src/host/shadow_chain_mgmt.h)
BUS_MIX_SENDS := $(shell awk '/^\#define BUS_MIX_SENDS /{print $$3}' ../../src/host/bus_mix.h)
SEND_BUSES := $(if $(filter BUS_MIX_SENDS,$(SEND_BUSES_RAW)),$(BUS_MIX_SENDS),$(SEND_BUSES_RAW))
SEND_FX_SLOTS := $(if $(filter MASTER_FX_SLOTS,$(SEND_SLOTS_RAW)),$(MASTER_FX_SLOTS),$(SEND_SLOTS_RAW))
ifeq ($(shell echo $(SEND_BUSES) | grep -c '^[0-9][0-9]*$$'),0)
$(error could not resolve SEND_BUSES to a number (raw "$(SEND_BUSES_RAW)"))
endif
ifeq ($(shell echo $(SEND_FX_SLOTS) | grep -c '^[0-9][0-9]*$$'),0)
$(error could not resolve SEND_FX_SLOTS to a number (raw "$(SEND_SLOTS_RAW)"))
endif

# Same reasoning as MASTER_FX_SLOTS above, for the bus cap: bus_route.h takes
# bus_count as a runtime parameter and holds no copy of SLOT_BUSES, so this is
# the one place the test's range is tied to the shipped cap.
SLOT_BUSES := $(shell awk '/^\#define SLOT_BUSES /{print $$3}' ../../src/modules/chain/dsp/chain_internal.h)
ifeq ($(strip $(SLOT_BUSES)),)
$(error could not read SLOT_BUSES from ../../src/modules/chain/dsp/chain_internal.h)
endif

.DEFAULT_GOAL := all
.PHONY: all test clean

all: $(TARGETS)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%: %.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

# shadow_led_queue.c decodes clip state from the scan, so it now needs
# clip_state.c and the two transport globals (see stub_transport_globals.c).
$(BUILD_DIR)/test_overtake_native_led_repaint: test_overtake_native_led_repaint.c ../../src/host/pad_layout_shim.c ../../src/host/shadow_led_queue.c ../../src/host/clip_state.c stub_transport_globals.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) -D_POSIX_C_SOURCE=200809L $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_overtake_midi_route: test_overtake_midi_route.c ../../src/host/shadow_overtake_midi.c ../../src/host/shadow_midi_filter.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_shadow_midi_filter: test_shadow_midi_filter.c ../../src/host/shadow_midi_filter.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

# The real shadow_midi.c, driven through midi_routing_init with fake slots and
# a fake MIDI_IN buffer: whether external MIDI reaches audio FX and Master FX.
$(BUILD_DIR)/test_cable2_fx_broadcast: test_cable2_fx_broadcast.c ../../src/host/shadow_midi.c ../../src/host/shadow_midi_filter.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -I../../src $(filter %.c,$^) -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_ui_midi_ring_order: test_ui_midi_ring_order.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_master_filter: test_master_filter.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS) -lm

$(BUILD_DIR)/test_speaker_eq: test_speaker_eq.c ../../src/host/speaker_eq.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS) -lm

$(BUILD_DIR)/test_json_span: test_json_span.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_midi_in_compact: test_midi_in_compact.c ../../src/host/shadow_midi_filter.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_midi_in_order_times: test_midi_in_order_times.c ../../src/host/shadow_midi_filter.c ../../src/host/pad_layout.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_rt_thread_audit: test_rt_thread_audit.c ../../src/host/rt_thread_audit.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_spi_tally: test_spi_tally.c ../../src/host/spi_tally.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

# Header-only unit: display_pull_serve lives in display_pull.h.
$(BUILD_DIR)/test_display_pull: test_display_pull.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

# Header-only unit: link_audio_in_trim_pos lives in link_audio.h, so the
# DEPFLAGS header tracking above is what keeps this honest when it changes.
$(BUILD_DIR)/test_link_audio_backlog_trim: test_link_audio_backlog_trim.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

# Header-only unit: starve concealment, depth alignment and the frame gate
# live in link_audio_conceal.h. It was written in #571 and never listed here,
# so CI had not run it once.
$(BUILD_DIR)/test_link_audio_conceal: test_link_audio_conceal.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

# Header-only unit: heal_tool_id_is_safe lives in heal_tool_id.h. schwung-heal
# itself cannot be exercised here (it setuid(0)s and bails when not root), so
# the filter is only testable as long as it stays out of the binary.
$(BUILD_DIR)/test_heal_tool_id: test_heal_tool_id.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

# Header-only unit, same reason: heal's command line lives in heal_args.h.
$(BUILD_DIR)/test_heal_args: test_heal_args.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_align_capture: test_align_capture.c ../../src/host/align_capture.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_master_fx_snapshot: test_master_fx_snapshot.c ../../src/host/master_fx_snapshot.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

# -lm on top of the shared LDFLAGS: the click voice is a decaying sine, so
# metronome_click.h calls sinf/expf. The generic pattern rule above does not
# link libm, and on glibc the failure is a link error rather than anything
# subtle.
$(BUILD_DIR)/test_forward_channel: test_forward_channel.c ../../src/host/forward_channel.h ../../src/host/shadow_chain_types.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $<

$(BUILD_DIR)/test_metronome_click: test_metronome_click.c ../../src/host/metronome_click.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS) -lm

$(BUILD_DIR)/test_metronome_announce: test_metronome_announce.c ../../src/host/metronome_announce.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

# -lm: sc_pass_index floors.
$(BUILD_DIR)/test_step_chance: test_step_chance.c ../../src/host/step_chance.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS) -lm

$(BUILD_DIR)/test_native_chance: test_native_chance.c ../../src/host/native_chance.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_step_chance_store: test_step_chance_store.c ../../src/host/step_chance_store.h ../../src/host/step_chance.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS) -lm

$(BUILD_DIR)/test_step_chance_gate: test_step_chance_gate.c ../../src/host/step_chance_gate.h ../../src/host/step_chance_store.h ../../src/host/step_chance.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS) -lm

$(BUILD_DIR)/test_step_menu: test_step_menu.c ../../src/host/step_menu.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_step_chance_follow: test_step_chance_follow.c ../../src/host/step_chance_follow.h ../../src/host/step_chance_store.h ../../src/host/step_chance.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS) -lm

$(BUILD_DIR)/test_mute_follow: test_mute_follow.c ../../src/host/mute_follow.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_song_abl_mix: test_song_abl_mix.c ../../src/host/song_abl_mix.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_resample_bridge_mode: test_resample_bridge_mode.c ../../src/host/resample_bridge_mode.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_bridge_silence_dither: test_bridge_silence_dither.c ../../src/host/bridge_silence_dither.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_link_audio_reorder: test_link_audio_reorder.c ../../src/host/link_audio_reorder.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_link_move_peer: test_link_move_peer.c ../../src/host/link_move_peer.h ../../src/host/link_audio.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_track_window: test_track_window.c ../../src/host/track_window.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_outside_solo: test_outside_solo.c ../../src/host/shadow_chain_mgmt.c ../../src/host/move_model.c ../../src/host/clip_state.c ../../src/host/lane_trace.c ../../src/host/shadow_scene_bus.c | $(BUILD_DIR)
	$(CC) -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -DMOVE_MODEL_PURE_ONLY $(DEPFLAGS) $(INCLUDES) -o $@ test_outside_solo.c ../../src/host/move_model.c ../../src/host/clip_state.c ../../src/host/lane_trace.c ../../src/host/shadow_scene_bus.c -lm

$(BUILD_DIR)/test_la_extra_tracks: test_la_extra_tracks.c ../../src/host/la_extra_tracks.h ../../src/host/link_audio.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_sampler_stem_path: test_sampler_stem_path.c ../../src/host/sampler_stem_path.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_sampler_wav_trim: test_sampler_wav_trim.c ../../src/host/sampler_wav_trim.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_shadow_metronome: test_shadow_metronome.c ../../src/host/shadow_metronome.c ../../src/host/metronome_click.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS) -lm

# relative_cc.h lives with the chain DSP rather than in src/host, so this one
# rule adds that include path. The header is standalone by construction (no
# chain_internal.h, which would drag in the whole plugin surface).
$(BUILD_DIR)/test_relative_cc: test_relative_cc.c ../../src/modules/chain/dsp/relative_cc.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) -I../../src/modules/chain/dsp $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_master_fx_slot_routing: test_master_fx_slot_routing.c ../../src/host/master_fx_key.h ../../src/host/shadow_chain_mgmt.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -DTEST_MASTER_FX_SLOTS=$(MASTER_FX_SLOTS) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_send_fx_key: test_send_fx_key.c ../../src/host/send_fx_key.h ../../src/host/master_fx_key.h ../../src/host/shadow_chain_mgmt.h ../../src/host/bus_mix.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -DTEST_SEND_BUSES=$(SEND_BUSES) -DTEST_SEND_FX_SLOTS=$(SEND_FX_SLOTS) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_ui_midi_out_ring: test_ui_midi_out_ring.c ../../src/host/ui_midi_out_ring.h ../../src/host/shadow_constants.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_fx_load_gate: test_fx_load_gate.c ../../src/host/fx_load_gate.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_slot_load_job: test_slot_load_job.c ../../src/host/slot_load_job.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_bus_mix: test_bus_mix.c ../../src/host/bus_mix.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_bus_route: test_bus_route.c ../../src/host/bus_route.h ../../src/modules/chain/dsp/chain_internal.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -DTEST_SLOT_BUSES=$(SLOT_BUSES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_split_voices_parse: test_split_voices_parse.c ../../src/host/split_voices_parse.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)

$(BUILD_DIR)/test_voice_send_source: test_voice_send_source.c ../../src/host/voice_send_source.h ../../src/host/bus_mix.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS) -lm

$(BUILD_DIR)/test_me_post_snapshot_fx: test_me_post_snapshot_fx.c ../../src/host/shadow_chain_mgmt.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $< -o $@ $(LDFLAGS)
$(BUILD_DIR)/test_boot_select_core: test_boot_select_core.c ../../src/host/boot_select_core.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

# tts_config.c is the one tts.json writer. It needs neither the engines nor
# the shim.
$(BUILD_DIR)/test_tts_config: test_tts_config.c ../../src/host/tts_config.c ../../src/host/tts_config.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) $(filter %.c,$^) -o $@ $(LDFLAGS)

# Same as relative_cc above: chain_idle_tick.h lives with the chain DSP and is
# standalone by construction (no chain_internal.h).
$(BUILD_DIR)/test_chain_idle_tick: test_chain_idle_tick.c ../../src/modules/chain/dsp/chain_idle_tick.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) -I../../src/modules/chain/dsp $< -o $@ $(LDFLAGS)

test: $(TARGETS)
	@for t in $(TARGETS); do \
		echo "==> $$t"; \
		$$t || exit 1; \
	done

clean:
	rm -rf $(BUILD_DIR)

# Header dependencies, included LAST. An included makefile's first target can
# become the default goal, which is why .DEFAULT_GOAL is set above — without it
# `make -C tests/host` built one target and said "up to date" for the rest.
-include $(TARGETS:=.d)

# Clip awareness. Both run from tests/fixtures/ because they read REAL Move
# captures and a real Song.abl from there -- see the file headers for why the
# fixtures are not synthetic.
$(BUILD_DIR)/test_clip_state: test_clip_state.c ../../src/host/clip_state.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -o $@ test_clip_state.c ../../src/host/clip_state.c

$(BUILD_DIR)/test_move_model: test_move_model.c ../../src/host/move_model.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -DMOVE_MODEL_PURE_ONLY $(DEPFLAGS) $(INCLUDES) -o $@ test_move_model.c ../../src/host/move_model.c -lm

$(BUILD_DIR)/test_move_model_sync: test_move_model_sync.c ../../src/host/pad_layout_shim.c ../../src/host/move_model_sync.c ../../src/host/edit_follow.c ../../src/host/edit_gesture.c ../../src/host/undo_timeline.c ../../src/host/move_info.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -DMOVE_INFO_SHM_PATH='"$(BUILD_DIR)/move_info_sync_test.shm"' -o $@ test_move_model_sync.c ../../src/host/pad_layout_shim.c ../../src/host/move_model_sync.c ../../src/host/edit_follow.c ../../src/host/edit_gesture.c ../../src/host/undo_timeline.c ../../src/host/move_info.c -lm -lpthread

$(BUILD_DIR)/test_pad_layout: test_pad_layout.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -o $@ test_pad_layout.c

$(BUILD_DIR)/test_pad_layout_shim: test_pad_layout_shim.c ../../src/host/pad_layout_shim.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -o $@ test_pad_layout_shim.c ../../src/host/pad_layout_shim.c

$(BUILD_DIR)/test_undo_timeline: test_undo_timeline.c ../../src/host/undo_timeline.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -o $@ test_undo_timeline.c ../../src/host/undo_timeline.c

$(BUILD_DIR)/test_lane_edit: test_lane_edit.c ../../src/host/lane_edit.c ../../src/host/lane_store.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -o $@ test_lane_edit.c ../../src/host/lane_edit.c ../../src/host/lane_store.c -lm

$(BUILD_DIR)/test_edit_follow: test_edit_follow.c ../../src/host/edit_follow.c ../../src/host/edit_gesture.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -o $@ test_edit_follow.c ../../src/host/edit_follow.c ../../src/host/edit_gesture.c -lm

# shadow_slot_clip_phase — slot -> track -> clip phase (Task 2 of automation
# lanes). Includes shadow_chain_mgmt.c rather than linking it, the way
# test_master_fx_permute.c does: the file is 5000 lines with file-static state
# and no test seam. gnu11 for the same reason that file's wrapper uses it, and
# the real clip_state.c is linked so the loop_start rebasing is proved against
# clip_phase_beats()'s BODY rather than against a fake that would inherit the
# test's own belief about it.
# lane_trace.c is LINKED, not stubbed: it owns the ring
# shadow_lanes_publish_driving pushes into, and a stub would put the ring back
# to one copy per translation unit. Disarmed it does nothing.
$(BUILD_DIR)/test_slot_clip_phase: test_slot_clip_phase.c ../../src/host/shadow_chain_mgmt.c ../../src/host/move_model.c ../../src/host/clip_state.c ../../src/host/lane_trace.c ../../src/host/shadow_scene_bus.c | $(BUILD_DIR)
	$(CC) -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -DMOVE_MODEL_PURE_ONLY $(DEPFLAGS) $(INCLUDES) -o $@ test_slot_clip_phase.c ../../src/host/move_model.c ../../src/host/clip_state.c ../../src/host/lane_trace.c ../../src/host/shadow_scene_bus.c -lm

# Send-bus FX receive MIDI (#680). Drives the real
# shadow_master_fx_forward_midi; includes shadow_chain_mgmt.c for the same
# reason test_slot_clip_phase does, and links the same set.
$(BUILD_DIR)/test_send_fx_midi: test_send_fx_midi.c ../../src/host/shadow_chain_mgmt.c ../../src/host/move_model.c ../../src/host/clip_state.c ../../src/host/lane_trace.c ../../src/host/shadow_scene_bus.c | $(BUILD_DIR)
	$(CC) -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -DMOVE_MODEL_PURE_ONLY $(DEPFLAGS) $(INCLUDES) -o $@ test_send_fx_midi.c ../../src/host/move_model.c ../../src/host/clip_state.c ../../src/host/lane_trace.c ../../src/host/shadow_scene_bus.c -lm

# lane_store — the pure breakpoint store (Task 1 of automation lanes).
$(BUILD_DIR)/test_lane_store: test_lane_store.c ../../src/host/lane_store.c ../../src/host/lane_store.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -o $@ test_lane_store.c ../../src/host/lane_store.c -lm

# lane_trace — the ring the lane diagnostic records through. Header-only, so
# the .c is the whole test; the header is named as a dependency.
$(BUILD_DIR)/test_lane_trace: test_lane_trace.c ../../src/host/lane_trace.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -o $@ test_lane_trace.c

# lane_lookahead — the one block of lead a p-lock needs to beat its own note.
$(BUILD_DIR)/test_lane_lookahead: test_lane_lookahead.c ../../src/host/lane_lookahead.h ../../src/host/lane_store.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -o $@ test_lane_lookahead.c -lm

# lane_serial — the `lanes:state` document (Task 8). Links the real
# lane_store.c rather than a fake: the document's whole job is to round-trip
# lane_t, so a stand-in would inherit the test's own belief about its layout.
$(BUILD_DIR)/test_lane_state_roundtrip: test_lane_state_roundtrip.c ../../src/host/lane_serial.c ../../src/host/lane_store.c ../../src/host/lane_serial.h ../../src/host/lane_store.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -o $@ test_lane_state_roundtrip.c ../../src/host/lane_serial.c ../../src/host/lane_store.c -lm

# rec_arm — Move's Record button, decoded from its LED (Task 7 of automation
# lanes). Header-only, so the .c is the whole test; the header is named as a
# prerequisite because without it an edit to the decode leaves a stale binary
# and `make test` reports PASS against the code you just changed.
$(BUILD_DIR)/test_rec_arm: test_rec_arm.c ../../src/host/rec_arm.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -o $@ test_rec_arm.c


$(BUILD_DIR)/test_move_info: test_move_info.c ../../src/host/move_info.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEPFLAGS) $(INCLUDES) -DMOVE_INFO_SHM_PATH='"$(BUILD_DIR)/move_info_test.shm"' -o $@ test_move_info.c ../../src/host/move_info.c -lm -lpthread -ldl
