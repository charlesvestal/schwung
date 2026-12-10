package main

import (
	"context"
	"encoding/json"
	"fmt"
	"log/slog"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"

	"nhooyr.io/websocket"
	"nhooyr.io/websocket/wsjson"
)

// ---------------------------------------------------------------------------
// RemoteUI — WebSocket bridge between browser clients and ShmParams
// ---------------------------------------------------------------------------

// RemoteUI manages WebSocket connections for the remote parameter UI.
// Each client can subscribe to one or more shadow chain slots; the poll
// loop fetches parameter values via ShmParams and pushes diffs.
//
// ShmParams may be nil at startup (shared memory not yet created) and will
// be lazily connected when the first request arrives.
type RemoteUI struct {
	app        *App                   // shares App's ONE lazily-attached param handle; see ensureShm
	shm        *ShmParams             // cached mirror of app.params(), so downstream reads can use ru.shm directly
	setRing    *ShmWebParamSetRing    // fast fire-and-forget param writes (~3ms)
	notifyRing *ShmWebParamNotifyRing // push-based param change notifications from shim
	basePath   string                 // e.g. /data/UserData/schwung — for locating module web_ui.html
	logger     *slog.Logger

	mu      sync.Mutex
	clients map[*ruClient]struct{}

	// refetchMu guards refetchTimers: one debounce timer per "slot|component".
	// See scheduleComponentRefetch.
	refetchMu     sync.Mutex
	refetchTimers map[string]*time.Timer

	// toolPresent latches whether an overtake tool was active on the previous
	// tool-tick, so a transition to "no tool" fires exactly one tool_info(gone)
	// signal to Tool-tab clients. Guarded by mu.
	toolPresent bool
	// toolID caches the last successfully probed overtake tool id while
	// toolPresent — so a subscribe that races mailbox contention can still
	// seed the client instead of dead-ending it on "no tool".
	toolID string
	// toolGoneStreak counts consecutive confirmed-absent ticks; tool-gone is
	// only signaled once it reaches the debounce threshold (a single absent
	// answer can be a stomped-mailbox artifact, and a false gone dead-ends
	// the client's tool UI).
	toolGoneStreak int

	// toolKick delivers a shim-pushed "rui_poll" digest (notify ring, F4 push
	// path) to toolTickLoop so it services Tool-tab clients immediately instead
	// of waiting for the next poll tick. Buffered(1); a pending kick is replaced
	// by the newer digest.
	toolKick chan string
	// lastToolNotify is the UnixNano of the last shim rui_poll push. While
	// recent, the tool ticker relaxes to a slow backstop — the notify ring is
	// the primary update source. Guarded by mu.
	lastToolNotify time.Time
	// lastToolFull throttles full tool-state reads/fan-outs: rapid edit streams
	// (FX knob drags) bump the rev per set_param, and servicing every kick with
	// a 64KB read + full push melts the WiFi link. Guarded by mu.
	lastToolFull time.Time

	// extrasMu guards the viz.extra_keys pump's state, all keyed by
	// "slot|component": the declared key list (so a push costs one read per key
	// and not a chain_params read on top of them; invalidated when the slot
	// poller sees that component's module change), when it last pushed, whether
	// a push is in flight, and the last value sent for each key.
	extrasMu    sync.Mutex
	extrasKeys  map[string]extrasDecl
	extrasLast  map[string]time.Time
	extrasBusy  map[string]bool
	extrasValue map[string]string

	// slotLoaded is the last listing's loaded components per slot (guarded by
	// mu), so the extras heartbeat walks the positions that exist without a
	// listing read of its own. Written by every slot walk.
	slotLoaded map[uint8][]string
}

// ruClient represents a single WebSocket connection.
type ruClient struct {
	conn *websocket.Conn
	// mu guards client STATE (subs, tool cursors). It must never be held
	// across a network write — a wedged client would then stall every loop
	// that touches this client's state for up to the write timeout.
	mu sync.Mutex
	// writeMu serialises conn writes (wsjson.Write allows one writer at a
	// time). Kept separate from mu so a stalled write blocks only writers.
	writeMu sync.Mutex

	// slots this client is subscribed to (slot index -> true)
	subs map[uint8]bool
	// whether this client is subscribed to master FX
	masterFxSub bool
	// whether this client is subscribed to the active overtake tool's UI
	toolSub bool
	// rev-gated tool polling: skip the heavy "state" snapshot read unless the
	// tool's cheap "rui_poll" digest (rev:on:tick:bpm) shows a content change.
	// Touched only from this client's WS read goroutine. toolSynced=false until
	// the first full fetch.
	toolSynced   bool
	toolLastRev  int64
	toolLastTick int64
	toolLastOn   bool      // last pushed play-state; start/stop EDGES must be pushed
	toolPlayAt   time.Time // last playhead push — rate-limited (edges exempt)
	// toolLastEditAt: when this client last sent an overtake CONTENT edit —
	// used to arm the quiet window only for edit STORMS (see handleSetParam).
	toolLastEditAt time.Time
	// toolQuietUntil: this client sent an overtake set_param recently, so it is
	// mid-edit. Skip snapshot pushes to it until the window passes — its UI is
	// optimistic and REJECTS echoes of its own edits anyway, and during a knob
	// drag those echoes (a 64KB read + ~150KB WS frame per rev bump) saturate
	// the WiFi link and stall everything for tens of seconds.
	toolQuietUntil time.Time
}

// per-slot cached state used by the poll loop.
type slotCache struct {
	params      map[string]string // key -> last known value
	hierarchies map[string]string // component -> last ui_hierarchy JSON
	modules     map[string]string // component -> last module ID
}

// --- Inbound message types (browser -> server) ---

type wsMessage struct {
	Type  string `json:"type"`
	Slot  *uint8 `json:"slot,omitempty"`
	Key   string `json:"key,omitempty"`
	Value string `json:"value,omitempty"`
}

// --- Outbound message types (server -> browser) ---

type wsHierarchy struct {
	Type      string          `json:"type"`
	Slot      uint8           `json:"slot"`
	Component string          `json:"component"`
	Data      json.RawMessage `json:"data"`
}

type wsChainParams struct {
	Type      string          `json:"type"`
	Slot      uint8           `json:"slot"`
	Component string          `json:"component"`
	Data      json.RawMessage `json:"data"`
}

// wsSlotInfo describes what a slot holds. FX / MidiFX list every position
// the chain reports (fx1..N), up to FXCap / MidiFXCap, so the page can offer
// the next empty one. A section named in Unknown ("synth", "midi_fx", "fx")
// was not read this time: the page keeps what it has rather than reading the
// absence as "empty". FX1/FX2/MidiFX1 are the original fixed fields.
type wsSlotInfo struct {
	Type      string   `json:"type"`
	Slot      uint8    `json:"slot"`
	Synth     string   `json:"synth"`
	FX1       string   `json:"fx1"`
	FX2       string   `json:"fx2"`
	MidiFX1   string   `json:"midi_fx1"`
	FX        []string `json:"fx"`
	MidiFX    []string `json:"midi_fx"`
	FXCap     int      `json:"fx_cap"`
	MidiFXCap int      `json:"midi_fx_cap"`
	Unknown   []string `json:"unknown,omitempty"`
}

// wsMasterFxInfo describes the master bus: FX is positional (entry i is
// master_fx:fx(i+1)), Cap long. Unknown means the listing did not complete
// and FX is absent -- keep what you have. FX1..FX4 are the original fields.
type wsMasterFxInfo struct {
	Type    string   `json:"type"`
	FX1     string   `json:"fx1"`
	FX2     string   `json:"fx2"`
	FX3     string   `json:"fx3"`
	FX4     string   `json:"fx4"`
	FX      []string `json:"fx"`
	Cap     int      `json:"cap"`
	Unknown bool     `json:"unknown,omitempty"`
}

type wsParamUpdate struct {
	Type   string            `json:"type"`
	Slot   uint8             `json:"slot"`
	Params map[string]string `json:"params"`
}

// wsToolInfo reports the active overtake tool to the Tool tab.
// id == "" means no tool with a remote UI is currently loaded.
type wsToolInfo struct {
	Type string `json:"type"`
	ID   string `json:"id"`
}

type wsCustomUI struct {
	Type      string `json:"type"`
	Slot      uint8  `json:"slot"`
	Component string `json:"component"`
	URL       string `json:"url"`
}

type wsError struct {
	Type    string `json:"type"`
	Message string `json:"message"`
}

// NewRemoteUI creates a RemoteUI. setRing may be nil (lazy connect on first
// use); the param handle always comes from app.params() (see ensureShm), never
// from a mapping of its own.
func NewRemoteUI(app *App, setRing *ShmWebParamSetRing, basePath string, logger *slog.Logger) *RemoteUI {
	return &RemoteUI{
		app:      app,
		setRing:  setRing,
		basePath: basePath,
		logger:   logger,
		clients:  make(map[*ruClient]struct{}),
		toolKick: make(chan string, 1),
	}
}

// overtakeParamPrefix is the param prefix for an active overtake tool's DSP
// The shim routes "overtake_dsp:<key>" GET/SET on the
// shadow_param ring straight to the loaded overtake DSP instance via
// shim_handle_param_special — the same path shadow_ui.js uses on-device.
const overtakeParamPrefix = "overtake_dsp:"

// setParam writes a param using the fast ring buffer if available,
// falling back to the old shared memory path.
func (ru *RemoteUI) setParam(slot uint8, key, value string) error {
	// Overtake-tool params: prefer the LOSSLESS web_param_set ring — drained by
	// the shim every SPI frame and dispatched straight to the overtake DSP (the
	// drain has an "overtake_dsp:" branch; requires the paired shim, deployed
	// together). Unlike the mailbox, ring entries cannot be stomped by the
	// device UI's fire-and-forget mailbox producer, which was killing overtake
	// edits in 500ms response timeouts (dropped beat-stretch/legato/nudge ops).
	// Oversized values (≥256B) still take the blocking mailbox (64KB cap).
	if strings.HasPrefix(key, overtakeParamPrefix) {
		if ring := ru.ensureSetRing(); ring != nil &&
			len(key) < webKeyLen && len(value) < webValueLen {
			if err := ring.SetParam(slot, key, value); err == nil {
				return nil
			}
			// Ring full/unwritable — fall through to the blocking mailbox
			// rather than dropping the edit (the loss class this path fixes).
		}
		if shm := ru.ensureShm(); shm != nil {
			return shm.SetParam(slot, key, value)
		}
		return fmt.Errorf("no shared memory available")
	}
	// A module load must take the blocking mailbox. The set ring is drained
	// by shadow_direct_set_param, which forwards to a module that is already
	// there; only the shadow_param handler hands "<comp>:module" to the
	// shim's slot loader (and routes master_fx:fxN:module to the bus loader).
	// Through the ring the write was accepted and silently did nothing.
	if isModuleLoadKey(key) {
		if shm := ru.ensureShm(); shm != nil {
			return shm.SetParam(slot, key, value)
		}
		return fmt.Errorf("no shared memory available")
	}
	if ring := ru.ensureSetRing(); ring != nil {
		return ring.SetParam(slot, key, value)
	}
	if shm := ru.ensureShm(); shm != nil {
		return shm.SetParamFast(slot, key, value)
	}
	return fmt.Errorf("no shared memory available")
}

// isModuleLoadKey reports whether a write replaces a module rather than
// setting one of its parameters: "synth:module", "fx1:module",
// "master_fx:fx2:module".
func isModuleLoadKey(key string) bool {
	return strings.HasSuffix(key, ":module")
}

// paramAnswered reports whether err came from an ANSWERED request — the shim
// published an error response (authoritative, e.g. "no overtake DSP is
// loaded") — rather than a mailbox-contention timeout (idle/response), where
// the truth is simply unknown this tick. Conflating the two is what caused
// both the gone→arrived flap loop and, inverted, unreachable gone detection.
func paramAnswered(err error) bool {
	return err != nil && strings.Contains(err.Error(), "param get error")
}

// activeOvertakeToolID returns the module id of the overtake tool currently
// loaded that opts into a remote UI by answering the
// "overtake_dsp:module_id" probe. known=false means the answer could not be
// determined this tick (no shm / mailbox contention timeout) — callers must
// NOT treat that as "no tool". A genuine no-tool state is id=="" with
// known==true (the shim answers the GET with an error response when no
// overtake DSP is loaded — distinguished from a timeout by the error text,
// not wall-clock).
func (ru *RemoteUI) activeOvertakeToolID(slot uint8) (id string, known bool) {
	shm := ru.ensureShm()
	if shm == nil {
		return "", false
	}
	id, err := shm.GetParam(slot, overtakeParamPrefix+"module_id")
	if err != nil {
		return "", paramAnswered(err)
	}
	return id, true
}

// ensureSetRing attempts to open the web param set ring if not yet connected.
// mu-guarded: the eager connect loop races WS handlers here, and a double
// OpenShmWebParamSetRing would yield two ring objects whose per-object mutex
// no longer serializes writes to the one shared-memory ring.
func (ru *RemoteUI) ensureSetRing() *ShmWebParamSetRing {
	ru.mu.Lock()
	defer ru.mu.Unlock()
	if ru.setRing != nil {
		return ru.setRing
	}
	ring := OpenShmWebParamSetRing()
	if ring != nil {
		ru.setRing = ring
		ru.logger.Info("web param set ring: connected (lazy)")
	}
	return ru.setRing
}

// ensureShm returns the shared param channel, caching it in ru.shm so the many
// call sites below that read ru.shm directly (rather than calling this again)
// see it too.
//
// It delegates to App - the manager keeps exactly ONE mapping of
// /dev/shm/schwung-param. This used to open its own second mapping, which is
// why the Remote UI could work fine while the CPU page reported no param
// channel at all: the two were independent handles racing the same segment's
// creation, and only one of them retried.
func (ru *RemoteUI) ensureShm() *ShmParams {
	ru.mu.Lock()
	defer ru.mu.Unlock()
	if ru.shm != nil {
		return ru.shm
	}
	if shm := ru.app.params(); shm != nil {
		ru.shm = shm
	}
	return ru.shm
}

// Start launches the background poll loop, notify reader, and periodic refresh.
func (ru *RemoteUI) Start(ctx context.Context) {
	go ru.pollLoop(ctx)
	go ru.notifyLoop(ctx)
	go ru.refreshLoop(ctx)
	go ru.toolTickLoop(ctx)
	go ru.setRingConnectLoop(ctx)
	go ru.extrasHeartbeatLoop(ctx)
}

// setRingConnectLoop connects the web param set ring EAGERLY at startup,
// retrying until the shim has created the segment. Lazy-on-first-use is not
// enough on this platform: something unlinks every /dev/shm/schwung-* segment
// shortly after stack start (early mmaps like the notify/params rings survive
// via their open mappings, but any LATER open gets ENOENT forever). Without
// this, the manager start races segment creation, the lazy open never
// succeeds, and overtake edits silently fall back to the stompable mailbox —
// re-introducing the 500ms-timeout dropped-edit failure the ring path exists
// to fix. Retry for ~2 min (covers slow boots), then give up quietly (the
// mailbox fallback still works, just degraded).
func (ru *RemoteUI) setRingConnectLoop(ctx context.Context) {
	for i := 0; i < 240; i++ {
		if ru.ensureSetRing() != nil {
			return
		}
		select {
		case <-ctx.Done():
			return
		case <-time.After(500 * time.Millisecond):
		}
	}
	ru.logger.Warn("web param set ring: gave up connecting — overtake edits will use the mailbox (degraded)")
}

// refreshLoop periodically re-reads all param values for subscribed slots.
// Catches any missed values from initial load or state drift. Runs every 5s
// with batched reads + yields to minimize impact on shadow_ui.js.
func (ru *RemoteUI) refreshLoop(ctx context.Context) {
	// Wait a long gap BETWEEN iterations rather than a fixed ticker interval.
	// sendInitialParamValues for a large module (Surge ~277 params) can take
	// 7–14 seconds; a 5s ticker would queue ticks and hammer the shm channel
	// continuously, starving handleSubscribe / sendHierarchy of access.
	const interval = 30 * time.Second

	for {
		select {
		case <-ctx.Done():
			return
		case <-time.After(interval):
		}

		shm := ru.ensureShm()
		if shm == nil {
			continue
		}

		activeSlots, _ := ru.activeSlotsAndMasterFx()
		for _, slot := range activeSlots {
			// One listing walk names the loaded positions; nothing is read for
			// a position that does not exist.
			ch := ru.walkSlot(ru.tryGet(), slot)
			for _, comp := range ch.loaded() {
				// Read shm once and fan out to all subscribers of this slot.
				ru.broadcastInitialParamValues(ctx, slot, comp, ru.subscribedClients(slot))
			}
		}

		// Overtake-tool backstop: if any client is viewing the Tool tab and an
		// overtake tool is active, re-read its "overtake_dsp:state"
		// and fan out. (The web UI's own re-subscribe poll drives the fast live
		// sync; this 30s loop just catches drift.)
		if toolClients := ru.subscribedToolClients(); len(toolClients) > 0 {
			if toolID, ok, err := shm.TryGetParam(0, overtakeParamPrefix+"module_id"); ok && err == nil && toolID != "" {
				if params, hit := ru.fetchAllParams(0, "overtake_dsp"); hit {
					for _, c := range toolClients {
						ru.writeJSONTry(ctx, c, wsParamUpdate{Type: "param_update", Slot: 0, Params: params})
					}
				}
			}
		}
	}
}

// blockingGet reads through the blocking mailbox path.
func (ru *RemoteUI) blockingGet() paramGetter {
	return func(slot uint8, key string) (string, error) {
		shm := ru.ensureShm()
		if shm == nil {
			return "", fmt.Errorf("no shared memory available")
		}
		return shm.GetParam(slot, key)
	}
}

// tryGet reads without waiting for the manager's own mutex: a background poll
// must never queue behind a user's write. A skipped read is NOT an answer.
func (ru *RemoteUI) tryGet() paramGetter {
	return func(slot uint8, key string) (string, error) {
		shm := ru.ensureShm()
		if shm == nil {
			return "", fmt.Errorf("no shared memory available")
		}
		v, ok, err := shm.TryGetParam(slot, key)
		if !ok {
			return "", fmt.Errorf("param channel busy (manager mutex held)")
		}
		return v, err
	}
}

// walkSlot reads a slot's listing and records which components are loaded.
// A walk with an unread section keeps the previous record.
func (ru *RemoteUI) walkSlot(get paramGetter, slot uint8) slotChain {
	ch := readSlotChain(get, slot)
	ru.mu.Lock()
	if ru.slotLoaded == nil {
		ru.slotLoaded = make(map[uint8][]string)
	}
	if _, seen := ru.slotLoaded[slot]; !seen || len(ch.unknownSections()) == 0 {
		ru.slotLoaded[slot] = ch.loaded()
	}
	ru.mu.Unlock()
	return ch
}

// loadedSlotComps is the last complete listing's loaded components for a slot.
func (ru *RemoteUI) loadedSlotComps(slot uint8) []string {
	ru.mu.Lock()
	defer ru.mu.Unlock()
	return append([]string(nil), ru.slotLoaded[slot]...)
}

// ServeHTTP upgrades the request to a WebSocket and handles messages.
func (ru *RemoteUI) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	// From the network, only this manager's own page may open the socket:
	// the library accepts an Origin whose host:port equals the request's
	// Host, or no Origin at all (not a browser; the sign-in gate still
	// applies). SameSite ignores the port, so a page on another port of this
	// host would otherwise carry the sign-in cookie. On the device (Pung
	// Sync, the shadow UI) any origin is taken, as before.
	conn, err := websocket.Accept(w, r, &websocket.AcceptOptions{
		InsecureSkipVerify: isLocalRequest(r),
	})
	if err != nil {
		ru.logger.Error("websocket accept failed", "err", err)
		return
	}

	client := &ruClient{
		conn: conn,
		subs: make(map[uint8]bool),
	}

	ru.mu.Lock()
	ru.clients[client] = struct{}{}
	ru.mu.Unlock()

	defer func() {
		ru.mu.Lock()
		delete(ru.clients, client)
		ru.mu.Unlock()
		conn.Close(websocket.StatusNormalClosure, "bye")
	}()

	ru.readLoop(r.Context(), client)
}

// requireShm tries to connect shared memory and sends an error if unavailable.
// Returns true if shm is ready.
func (ru *RemoteUI) requireShm(ctx context.Context, c *ruClient) bool {
	if ru.ensureShm() != nil {
		return true
	}
	ru.sendError(ctx, c, "shared memory not available (Move may still be starting)")
	return false
}

// readLoop processes inbound messages from a single client.
func (ru *RemoteUI) readLoop(ctx context.Context, c *ruClient) {
	for {
		var msg wsMessage
		if err := wsjson.Read(ctx, c.conn, &msg); err != nil {
			// Client disconnected or context cancelled — normal.
			ru.logger.Debug("ws read done", "err", err)
			return
		}

		switch msg.Type {
		case "subscribe":
			ru.handleSubscribe(ctx, c, msg)
		case "unsubscribe":
			ru.handleUnsubscribe(c, msg)
		case "set_param":
			ru.handleSetParam(ctx, c, msg)
		case "get_hierarchy":
			ru.handleGetHierarchy(ctx, c, msg)
		case "subscribe_master_fx":
			ru.handleSubscribeMasterFx(ctx, c)
		case "unsubscribe_master_fx":
			ru.handleUnsubscribeMasterFx(c)
		case "subscribe_tool":
			ru.handleSubscribeTool(ctx, c)
		case "unsubscribe_tool":
			ru.handleUnsubscribeTool(c)
		case "refetch_tool":
			ru.handleRefetchTool(ctx, c)
		case "set_master_fx_param":
			ru.handleSetMasterFxParam(ctx, c, msg)
		default:
			ru.sendError(ctx, c, "unknown message type: "+msg.Type)
		}
	}
}

func (ru *RemoteUI) handleSubscribe(ctx context.Context, c *ruClient, msg wsMessage) {
	slot := ru.slotFromMsg(msg)

	c.mu.Lock()
	c.subs[slot] = true
	c.mu.Unlock()

	ru.logger.Info("ws subscribe", "slot", slot)

	if !ru.requireShm(ctx, c) {
		return
	}

	// Send slot info (which components are loaded). The one listing it reads
	// is what every step below works from -- a position is never re-read.
	ch := ru.sendSlotInfo(ctx, c, slot)

	// Give the synth priority: send its custom_ui (if any) AND its hierarchy +
	// chain_params BEFORE the (potentially multi-second) sendSlotSettings retry
	// block. A data-driven custom UI (e.g. jv880 builds its controls from
	// chain_params) then has its metadata on the first request and renders
	// immediately instead of polling for it; embedded-layout UIs just start
	// loading sooner. The iframe seeds values from the parent cache on subscribe.
	if synthID, known := ch.moduleOf("synth"); known && synthID != "" {
		if url := ru.findModuleWebUI(synthID); url != "" {
			ru.sendCustomUI(ctx, c, slot, "synth", url)
		}
		ru.sendHierarchy(ctx, c, slot, "synth")
		ru.sendChainParams(ctx, c, slot, "synth")
	}

	// Send slot-level settings + mapped knobs FIRST so the top of the UI
	// populates immediately — otherwise they'd be blocked behind potentially
	// many seconds of sendInitialParamValues for param-heavy modules.
	ru.sendSlotSettings(ctx, c, slot)

	// Send hierarchy and chain_params for the remaining components, plus initial
	// param values for every component (synth metadata already sent above).
	for _, comp := range ch.loaded() {
		modID, _ := ch.moduleOf(comp)
		if comp != "synth" {
			// An audio/MIDI FX may ship its own web_ui.html too; the client
			// renders it inside that component's section.
			if url := ru.findModuleWebUI(modID); url != "" {
				ru.sendCustomUI(ctx, c, slot, comp, url)
			}
			ru.sendHierarchy(ctx, c, slot, comp)
			ru.sendChainParams(ctx, c, slot, comp)
		}
		// Fetch initial param values (one-time on subscribe).
		ru.sendInitialParamValues(ctx, c, slot, comp)
	}
}

// slotSettingKeys are the slot-level params to send to the web UI.
var slotSettingKeys = []string{
	"slot:volume", "slot:muted", "slot:soloed",
	"slot:receive_channel", "slot:forward_channel",
	"lfo1:enabled", "lfo1:shape", "lfo1:shape_name", "lfo1:rate_hz", "lfo1:rate_div",
	"lfo1:sync", "lfo1:depth", "lfo1:polarity", "lfo1:target", "lfo1:target_param",
	"lfo2:enabled", "lfo2:shape", "lfo2:shape_name", "lfo2:rate_hz", "lfo2:rate_div",
	"lfo2:sync", "lfo2:depth", "lfo2:polarity", "lfo2:target", "lfo2:target_param",
}

func (ru *RemoteUI) sendSlotSettings(ctx context.Context, c *ruClient, slot uint8) {
	params := make(map[string]string)

	// Slot settings — use getParamWithRetry so a transient busy shm channel
	// during subscribe doesn't leave dropdowns (recv/fwd channel etc.) stuck
	// defaulted to their first option instead of the real device value.
	for _, key := range slotSettingKeys {
		val := ru.getParamWithRetry(slot, key, 3)
		if val != "" {
			params[key] = val
		}
	}

	// Knob mappings (knob_1_name..knob_8_name, knob_1_value..knob_8_value)
	for i := 1; i <= 8; i++ {
		nameKey := fmt.Sprintf("knob_%d_name", i)
		valKey := fmt.Sprintf("knob_%d_value", i)
		if name := ru.getParamWithRetry(slot, nameKey, 2); name != "" {
			params[nameKey] = name
		}
		if val := ru.getParamWithRetry(slot, valKey, 2); val != "" {
			params[valKey] = val
		}
	}

	if len(params) > 0 {
		ru.writeJSON(ctx, c, wsParamUpdate{Type: "param_update", Slot: slot, Params: params})
	}
}

// sendInitialParamValues sends all current param values for a component.
// Prefers the module's "all" key (single shm call returning a JSON object of
// every value) for speed; falls back to fetching each chain_params entry
// individually when "all" isn't supported.
func (ru *RemoteUI) sendInitialParamValues(ctx context.Context, c *ruClient, slot uint8, comp string) {
	// Fetch hierarchy-level params first so the preset browser (count/name)
	// populates BEFORE the slower value fetch — otherwise the user sees
	// "1/0 Preset 0" until all individual params arrive.
	ru.sendHierarchyParams(ctx, c, slot, comp)

	// Read the declaration FIRST: it is what tells us whether the "state"
	// fast path below is really a param map for this component.
	params := ru.fetchChainParams(slot, comp)

	// Fast path: "state" returns every param in one round-trip.
	if all, ok := ru.fetchAllParams(slot, comp); ok && stateCoversParams(all, comp, params) {
		ru.writeJSON(ctx, c, wsParamUpdate{Type: "param_update", Slot: slot, Params: all})
		ru.logger.Info("initial params: sent via 'state'", "slot", slot, "comp", comp, "count", len(all))
		if xb := ru.fetchExtraKeysFrom(slot, comp, params); len(xb) > 0 {
			ru.writeJSON(ctx, c, wsParamUpdate{Type: "param_update", Slot: slot, Params: xb})
		}
		return
	}

	if len(params) == 0 {
		return
	}

	// EXTRAS FIRST. A viz extra key is what a module's own drawing is made of
	// -- for stacks the whole progression arrives as `prog`, so the roll, the
	// chord strip and the playhead cannot paint without it. Fetched after the
	// 53-param sweep it landed ~300ms late and the picture visibly lagged the
	// selection. The ordinary controls can populate a beat later; the picture
	// is the thing being looked at.
	if xb := ru.fetchExtraKeysFrom(slot, comp, params); len(xb) > 0 {
		ru.writeJSON(ctx, c, wsParamUpdate{Type: "param_update", Slot: slot, Params: xb})
	}

	ru.logger.Info("initial params: fetching", "slot", slot, "comp", comp, "count", len(params))

	// Fetch in batches of 8, yielding between batches so shadow_ui.js
	// gets time on the shared param channel. Send each batch immediately
	// so the browser populates progressively.
	const batchSize = 8
	batch := make(map[string]string, batchSize)
	fetched := 0

	for i, p := range params {
		if p.Key == "" {
			continue
		}
		fullKey := comp + ":" + p.Key
		val, err := ru.shm.GetParam(slot, fullKey)
		if err != nil {
			continue
		}
		batch[fullKey] = val
		fetched++

		// Send batch and yield
		if len(batch) >= batchSize || i == len(params)-1 {
			if len(batch) > 0 {
				ru.writeJSON(ctx, c, wsParamUpdate{Type: "param_update", Slot: slot, Params: batch})
				batch = make(map[string]string, batchSize)
			}
			// Yield to let shadow_ui.js use the param channel
			time.Sleep(20 * time.Millisecond)
		}
	}

	ru.logger.Info("initial params: done", "slot", slot, "comp", comp, "fetched", fetched)
}

// fetchAllParams reads the plugin's "state" key (a JSON object of every param
// value used for save/restore) and flattens it into a param_update payload.
// Returns (nil, false) if the module doesn't support "state". This is the
// expensive shm read, factored out so a single read can fan out to multiple
// subscribers (see broadcastInitialParamValues).
func (ru *RemoteUI) fetchAllParams(slot uint8, comp string) (map[string]string, bool) {
	raw, err := ru.shm.GetParam(slot, comp+":state")
	if err != nil || raw == "" || raw[0] != '{' {
		return nil, false
	}
	var values map[string]any
	if json.Unmarshal([]byte(raw), &values) != nil {
		// A "state" snapshot that filled the whole param buffer has almost
		// certainly truncated mid-token → invalid JSON → we drop it here and the
		// browser silently stops refreshing this component. Surface it so the
		// failure is diagnosable instead of a mystery "frozen" remote UI; the
		// module must gate its large snapshot fields below the 64KB cap.
		if len(raw) >= paramValueLen {
			ru.logger.Warn("remote UI: snapshot truncated at the param buffer cap → invalid JSON, dropping (component won't refresh)",
				"comp", comp, "cap", paramValueLen)
		}
		return nil, false
	}
	params := make(map[string]string, len(values))
	for k, v := range values {
		switch tv := v.(type) {
		case string:
			params[comp+":"+k] = tv
		case float64:
			params[comp+":"+k] = strconv.FormatFloat(tv, 'f', -1, 64)
		case bool:
			if tv {
				params[comp+":"+k] = "1"
			} else {
				params[comp+":"+k] = "0"
			}
		default:
			// Skip null/array/object fields
		}
	}
	if len(params) == 0 {
		return nil, false
	}
	return params, true
}

// broadcastInitialParamValues sends a component's full param set to every
// subscriber of a slot, reading shared memory ONCE and fanning the result out —
// instead of re-reading per client. Avoids redundant heavy shm reads (e.g. the
// jv880 365-param "state" blob) when multiple clients view the same slot, such
// as a popped-out window alongside the main tab. Falls back to the per-client
// streaming path for modules that don't support the "state" fast path.
func (ru *RemoteUI) broadcastInitialParamValues(ctx context.Context, slot uint8, comp string, clients []*ruClient) {
	if len(clients) == 0 {
		return
	}
	hierParams := ru.fetchHierarchyParams(slot, comp)
	declared := ru.fetchChainParams(slot, comp)
	allParams, ok := ru.fetchAllParams(slot, comp)
	if !ok || !stateCoversParams(allParams, comp, declared) {
		// No usable "state" fast path — fall back to per-client streaming.
		for _, c := range clients {
			ru.sendInitialParamValues(ctx, c, slot, comp)
		}
		return
	}
	extraParams := ru.fetchExtraKeysFrom(slot, comp, declared)
	for _, c := range clients {
		if len(hierParams) > 0 {
			ru.writeJSON(ctx, c, wsParamUpdate{Type: "param_update", Slot: slot, Params: hierParams})
		}
		if len(extraParams) > 0 {
			ru.writeJSON(ctx, c, wsParamUpdate{Type: "param_update", Slot: slot, Params: extraParams})
		}
		ru.writeJSON(ctx, c, wsParamUpdate{Type: "param_update", Slot: slot, Params: allParams})
	}
	ru.logger.Info("initial params: sent via 'state' (coalesced)", "slot", slot, "comp", comp, "count", len(allParams), "clients", len(clients))
}

// fetchHierarchyParams reads the preset-browser params (count_param, list_param,
// name_param) referenced by the ui_hierarchy and returns their values. Factored
// out of sendHierarchyParams so the read can fan out to multiple subscribers.
func (ru *RemoteUI) fetchHierarchyParams(slot uint8, comp string) map[string]string {
	raw, err := ru.shm.GetParam(slot, comp+":ui_hierarchy")
	if err != nil || raw == "" {
		return nil
	}

	// Parse just enough to extract level params
	var hier struct {
		Levels map[string]struct {
			ListParam  string `json:"list_param"`
			CountParam string `json:"count_param"`
			NameParam  string `json:"name_param"`
		} `json:"levels"`
	}
	if json.Unmarshal([]byte(raw), &hier) != nil {
		return nil
	}

	params := make(map[string]string)
	seen := make(map[string]bool)
	for _, level := range hier.Levels {
		for _, key := range []string{level.ListParam, level.CountParam, level.NameParam} {
			if key == "" || seen[key] {
				continue
			}
			seen[key] = true
			fullKey := comp + ":" + key
			if val, err := ru.shm.GetParam(slot, fullKey); err == nil && val != "" {
				params[fullKey] = val
			}
		}
	}
	return params
}

// sendHierarchyParams extracts preset-browser params (count_param, list_param,
// name_param) from the ui_hierarchy and sends their values to one client.
func (ru *RemoteUI) sendHierarchyParams(ctx context.Context, c *ruClient, slot uint8, comp string) {
	params := ru.fetchHierarchyParams(slot, comp)
	if len(params) > 0 {
		ru.writeJSON(ctx, c, wsParamUpdate{Type: "param_update", Slot: slot, Params: params})
	}
}

func (ru *RemoteUI) handleUnsubscribe(c *ruClient, msg wsMessage) {
	slot := ru.slotFromMsg(msg)
	c.mu.Lock()
	delete(c.subs, slot)
	c.mu.Unlock()
	ru.logger.Info("ws unsubscribe", "slot", slot)
}

func (ru *RemoteUI) handleSetParam(ctx context.Context, c *ruClient, msg wsMessage) {
	if !ru.requireShm(ctx, c) {
		return
	}
	slot := ru.slotFromMsg(msg)
	if msg.Key == "" {
		ru.sendError(ctx, c, "set_param requires key")
		return
	}
	// Overtake CONTENT edits mark the sender mid-edit: snapshot echoes back to
	// it are suppressed for a short window (see ruClient.toolQuietUntil) — its
	// optimistic UI rejects them anyway. Selection/transport/focus keys are
	// EXEMPT: for those the snapshot IS the requested data (the newly selected
	// clip's notes, the focused CC lane), not an echo — arming quiet for them
	// just made the client's own request feel laggy.
	// STORM-ONLY: a single discrete edit (beat stretch, legato, one note op)
	// does NOT arm the window — the browser can't optimistically render
	// destructive ops, so the snapshot echo IS the result and deferring it
	// just reads as lag. Only a rapid successive stream (knob drag, note
	// drag) arms it; the optimistic UI covers those.
	if strings.HasPrefix(msg.Key, overtakeParamPrefix) &&
		!strings.HasSuffix(msg.Key, "_ruisel") &&
		!strings.HasSuffix(msg.Key, ":transport") &&
		!strings.HasSuffix(msg.Key, "_cc_focus") {
		now := time.Now()
		c.mu.Lock()
		if now.Sub(c.toolLastEditAt) < 250*time.Millisecond {
			c.toolQuietUntil = now.Add(300 * time.Millisecond)
		}
		c.toolLastEditAt = now
		c.mu.Unlock()
	}
	if reason := moduleLoadRefusal(ru.basePath, msg.Key, msg.Value); reason != "" {
		ru.logger.Warn("set_param refused", "slot", slot, "key", msg.Key, "value", msg.Value, "reason", reason)
		ru.sendError(ctx, c, "set_param refused: "+reason)
		return
	}
	writeAnswered := true
	if err := ru.setParam(slot, msg.Key, msg.Value); err != nil {
		ru.logger.Error("set_param failed", "slot", slot, "key", msg.Key, "err", err)
		// A module load can outlast the mailbox wait and still land (the
		// shim holds the answer until the loader finishes), so a timeout is
		// not news about the slot: fall through and re-describe it anyway.
		// A REFUSAL is: the shim answered, and nothing is coming.
		if !isModuleLoadKey(msg.Key) || paramSetRefused(err) {
			ru.sendError(ctx, c, "set_param failed: "+err.Error())
			return
		}
		writeAnswered = false
	}

	// After setting a preset-related param, re-read all component params
	// plus hierarchy params (preset name/count) and push to all subscribers.
	// A preset change reshuffles every param inside the module, so we need
	// to refetch the full set — not just the preset metadata.
	parts := strings.SplitN(msg.Key, ":", 2)
	if len(parts) == 2 {
		comp := parts[0]
		paramKey := parts[1]
		if paramKey == "preset" || paramKey == "preset_index" || strings.HasSuffix(paramKey, "_index") {
			go func() {
				time.Sleep(50 * time.Millisecond) // Let the plugin process the change
				// Read shm once and fan out to all subscribers of this slot.
				ru.broadcastInitialParamValues(ctx, slot, comp, ru.subscribedClients(slot))
			}()
		} else if paramKey == "module" && isChainComponent(comp) {
			// A module swap replaces the component outright: its hierarchy,
			// chain_params and values all belong to the new module. Re-run the
			// subscribe sequence for every subscriber of the slot once the load
			// has ENDED -- landed, failed, or the cap -- and tell the client
			// that asked when it did not land. One goroutine per request,
			// bounded by the cap, and it stops if that client goes away (the
			// poller then catches the change for everyone else).
			want := msg.Value
			if want == "none" {
				want = ""
			}
			go func() {
				r := waitSlotLoad(ctx, ru.blockingGet(), slot, comp, want, writeAnswered, defaultLoadWait)
				if r.Outcome == loadCancelled {
					return
				}
				if r.Outcome != loadLanded {
					ru.logger.Warn("remote UI module load did not land", "slot", slot, "comp", comp,
						"module", want, "outcome", r.Outcome, "detail", r.Detail)
					ru.sendError(ctx, c, loadFailureMessage(slotPositionLabel(slot, comp), want, r))
				}
				for _, sc := range ru.subscribedClients(slot) {
					ru.handleSubscribe(ctx, sc, wsMessage{Type: "subscribe", Slot: &slot})
				}
			}()
		} else if isChainComponent(comp) {
			ru.scheduleComponentRefetch(ctx, slot, comp)
		}
	}
}

// paramSetRefused reports an ANSWERED write error: the shim replied that it
// would not take the write, as opposed to a timeout, after which it may still
// land.
func paramSetRefused(err error) bool {
	return err != nil && strings.Contains(err.Error(), "param set error")
}

// moduleSwapWait bounds a module-load wait (waitSlotLoad / waitMasterFxLoad);
// past it the position is re-described as it stands.
const moduleSwapWait = 20 * time.Second

// moduleSwapSettle is how long after a "<comp>:module" write the slot is
// re-described to its subscribers. The write is staged on the shim's slot
// loader (dlopen + create_instance off the SPI callback), so the answer can
// arrive before the new module is installed.
const moduleSwapSettle = 400 * time.Millisecond

// refetchDebounce is how long after the LAST write of a gesture the component's
// params are re-read. Long enough that a knob drag produces one re-read at the
// end rather than one per sample, short enough to read as immediate.
const refetchDebounce = 250 * time.Millisecond

// scheduleComponentRefetch re-reads a component's params shortly after a write
// and pushes them to every subscriber.
//
// The manager does NOT poll params (2eef0766 removed that — it was starving
// shadow_ui.js of the shared param channel), so after a set_param the browser
// only knows about the key it just wrote. That is fine while one write changes
// one param, and wrong the moment it doesn't: a MACRO changes several, and the
// ones it moved stayed stale on screen until the tab was reloaded. Tape Echo
// 2's TIME knob drives repeat_rate, so the head readout beside it — computed
// from repeat_rate — sat at the old delay while the echo audibly moved.
//
// Debounced rather than immediate, and coalesced per component, because a knob
// drag is a stream of writes and each re-read is a full param sweep over the
// same channel the device UI is using. One sweep per gesture, not per sample.
//
// This is the same shape as the preset re-fetch above, which has always done
// it unconditionally for the one case anybody had hit.
func (ru *RemoteUI) scheduleComponentRefetch(ctx context.Context, slot uint8, comp string) {
	k := fmt.Sprintf("%d|%s", slot, comp)

	ru.refetchMu.Lock()
	defer ru.refetchMu.Unlock()
	if ru.refetchTimers == nil {
		ru.refetchTimers = make(map[string]*time.Timer)
	}
	if t, ok := ru.refetchTimers[k]; ok {
		// Still within the window — push it out rather than stacking a second.
		t.Reset(refetchDebounce)
		return
	}
	ru.refetchTimers[k] = time.AfterFunc(refetchDebounce, func() {
		ru.refetchMu.Lock()
		delete(ru.refetchTimers, k)
		ru.refetchMu.Unlock()

		clients := ru.subscribedClients(slot)
		if len(clients) == 0 {
			return
		}
		ru.broadcastInitialParamValues(ctx, slot, comp, clients)
	})
}

func (ru *RemoteUI) handleGetHierarchy(ctx context.Context, c *ruClient, msg wsMessage) {
	if !ru.requireShm(ctx, c) {
		return
	}
	slot := ru.slotFromMsg(msg)
	ch := ru.sendSlotInfo(ctx, c, slot)
	for _, comp := range ch.loaded() {
		modID, _ := ch.moduleOf(comp)
		// Any component may ship a web_ui.html, not just the synth: an audio
		// FX gets its panel rendered inside its own section (the client keys
		// custom UIs by component). findModuleWebUI already searches audio_fx
		// and midi_fx.
		if url := ru.findModuleWebUI(modID); url != "" {
			ru.sendCustomUI(ctx, c, slot, comp, url)
		}
		ru.sendHierarchy(ctx, c, slot, comp)
		ru.sendChainParams(ctx, c, slot, comp)
	}
}

func (ru *RemoteUI) handleSubscribeMasterFx(ctx context.Context, c *ruClient) {
	c.mu.Lock()
	c.masterFxSub = true
	c.mu.Unlock()

	ru.logger.Info("ws subscribe master_fx")

	if !ru.requireShm(ctx, c) {
		return
	}

	// Send master FX info (which modules are loaded) -- one listing read,
	// which the loop below works from.
	mfx := ru.sendMasterFxInfo(ctx, c)

	// Send hierarchy and chain_params for each loaded master FX position.
	for i, modID := range mfx.Modules {
		if modID == "" {
			continue
		}
		compName := masterFxComp(i + 1)
		// A Master FX position is an ordinary audio FX module in a different
		// place, so it may ship a web_ui.html exactly as it does in a chain
		// slot — findModuleWebUI already searches audio_fx. Only this send was
		// missing, which is why the same module offered its panel on a track
		// and the generated rows on the master bus (#354).
		if url := ru.findModuleWebUI(modID); url != "" {
			ru.sendCustomUI(ctx, c, 0, compName, url)
		}
		ru.sendHierarchy(ctx, c, 0, compName)
		ru.sendChainParams(ctx, c, 0, compName)
		ru.sendInitialParamValues(ctx, c, 0, compName)
	}
}

func (ru *RemoteUI) handleUnsubscribeMasterFx(c *ruClient) {
	c.mu.Lock()
	c.masterFxSub = false
	c.mu.Unlock()
	ru.logger.Info("ws unsubscribe master_fx")
}

// handleSubscribeTool serves the active overtake tool's remote UI. An overtake
// tool occupies no chain slot — its DSP is dlopen'd in the shim
// as overtake_dsp_gen_inst and addressed via the "overtake_dsp:" prefix. We
// discover it by probing overtake_dsp:module_id, serve its web_ui.html under
// the "tool" component, and seed values from overtake_dsp:state. A tool_info
// with id=="" tells the Tool tab that nothing is loaded.
func (ru *RemoteUI) handleSubscribeTool(ctx context.Context, c *ruClient) {
	c.mu.Lock()
	c.toolSub = true
	c.toolSynced = false // force the next poll to do a full fetch
	c.mu.Unlock()

	ru.logger.Info("ws subscribe tool")

	if !ru.requireShm(ctx, c) {
		return
	}

	toolID, known := ru.activeOvertakeToolID(0)
	if !known {
		// Contention at subscribe time — do NOT seed "no tool" (the client
		// subscribes exactly once; a false empty seed dead-ends the tab).
		// Fall back to the cached id if a tool is latched present.
		ru.mu.Lock()
		if ru.toolPresent {
			toolID = ru.toolID
		}
		ru.mu.Unlock()
	}
	if toolID != "" {
		// Consume the arrival edge BEFORE any network write: this client is
		// being seeded right here, and it became visible to the ticker's
		// subscribedToolClients() the moment toolSub was set above — if the
		// ticker won the edge race mid-seed it would announceToolArrival a
		// second custom_ui and reload the just-built iframe.
		ru.markToolPresent()
	}
	ru.writeJSON(ctx, c, wsToolInfo{Type: "tool_info", ID: toolID})
	if toolID == "" {
		return
	}
	if url := ru.findModuleWebUI(toolID); url != "" {
		ru.sendCustomUI(ctx, c, 0, "tool", url)
	}
	// Seed the tool's params from overtake_dsp:state (flat snapshot fields).
	if params, ok := ru.fetchAllParams(0, "overtake_dsp"); ok {
		ru.writeJSON(ctx, c, wsParamUpdate{Type: "param_update", Slot: 0, Params: params})
	}
	ru.logger.Info("ws subscribe: served overtake tool remote UI", "tool", toolID)
}

func (ru *RemoteUI) handleUnsubscribeTool(c *ruClient) {
	c.mu.Lock()
	c.toolSub = false
	c.toolSynced = false
	c.mu.Unlock()
	ru.logger.Info("ws unsubscribe tool")
}

// handleRefetchTool is retained only so browsers that still send "refetch_tool"
// on a timer don't get an "unknown message type" error. It is now a NO-OP: the
// server-side toolTickLoop drives all Tool-tab updates (coalesced across clients
// + rev-gated). A per-client poll here would double-read the shm channel and
// race the ticker on the per-client rev cursors. Updates still reach the browser
// via pushed param_update messages, exactly as before.
func (ru *RemoteUI) handleRefetchTool(_ context.Context, _ *ruClient) {}

// toolTickLoop drives the overtake-tool remote UI from the SERVER, replacing the
// per-client browser-driven "refetch_tool" poll. When >=1 client is viewing the
// Tool tab it reads the tool's cheap "rui_poll" digest once per tick and does the
// single expensive "state" read only on a rev change — fanned out to every stale
// tool client at once (coalesced: N tabs = 1 read, not N). Between edits it
// pushes only the moving playhead. With no tool clients it touches no shm at all.
//
// Cadence adapts: ~100ms while a tool is actively playing/editing (tighter than
// the old browser 150–500ms poll → snappier device→browser sync), backing off
// when a tool tab is open but idle so steady-state shm traffic stays low.
func (ru *RemoteUI) toolTickLoop(ctx context.Context) {
	const noClientsInterval = 500 * time.Millisecond
	const idleInterval = 400 * time.Millisecond
	const liveInterval = 100 * time.Millisecond
	// While the shim is pushing rui_poll digests through the notify ring (F4
	// push path), kicks are the primary update source and the poll degrades to
	// a slow backstop that only catches a stalled/overflowed ring.
	const pushBackstopInterval = 2 * time.Second
	const notifyFreshWindow = 15 * time.Second
	const retryInterval = 150 * time.Millisecond
	interval := noClientsInterval
	for {
		var kicked string
		select {
		case <-ctx.Done():
			return
		case kicked = <-ru.toolKick:
		case <-time.After(interval):
		}
		clients := ru.subscribedToolClients()
		if len(clients) == 0 {
			interval = noClientsInterval
			continue
		}
		shm := ru.ensureShm()
		if shm == nil {
			interval = idleInterval
			continue
		}
		active, pending := ru.serviceToolClients(ctx, shm, clients, kicked)
		ru.mu.Lock()
		notifyFresh := !ru.lastToolNotify.IsZero() && time.Since(ru.lastToolNotify) < notifyFreshWindow
		ru.mu.Unlock()
		switch {
		case pending:
			// A stale client was deferred (edit-quiet window or full-read
			// throttle) — retry soon so it syncs right after the window.
			interval = retryInterval
		case notifyFresh:
			interval = pushBackstopInterval
		case active:
			interval = liveInterval
		default:
			interval = idleInterval
		}
	}
}

// serviceToolClients performs one rev-gated tool poll and fans the result out to
// all Tool-tab clients. A single shm read per tick; the per-client rev/tick
// cursors (guarded by c.mu) decide who receives the full snapshot vs. just the
// playhead. Returns true when the tool is "active" (playing, content changed, or
// the channel was busy mid-edit) so the caller keeps the tighter cadence.
func (ru *RemoteUI) serviceToolClients(ctx context.Context, shm *ShmParams, clients []*ruClient, kicked string) (active, pending bool) {
	var digest string
	if kicked != "" {
		// Shim-pushed digest (notify ring) — no shm read needed at all.
		digest = kicked
	} else {
		var ok bool
		var err error
		digest, ok, err = shm.TryGetParam(0, overtakeParamPrefix+"rui_poll")
		if !ok {
			// Mutex busy (a concurrent SetParam or another read). SKIP this tick
			// rather than escalate to the heavy "state" read — escalating on
			// contention defeats the rev-gate exactly when the channel is busiest
			// (self-amplifying under load). Stay on the fast cadence: busy means a
			// user is actively editing, so we want to catch up promptly.
			return true, false
		}
		if err != nil {
			if paramAnswered(err) {
				// The shim ANSWERED with an error: no overtake DSP is serving
				// rui_poll — either no tool is loaded (gone path below) or a
				// legacy tool without the key (module_id disambiguates).
				// Genuine unloads surface as exactly this, so it must flow
				// into the no-digest path or tool-gone becomes unreachable.
				digest = ""
			} else {
				// Contention timeout — NOT evidence the tool is gone. Treating
				// it as absence made the manager flap gone→arrived every few
				// seconds under device-side param load: each false arrival
				// reset every client's cursors and re-pushed a full snapshot.
				// Skip the tick; the next poll/kick retries.
				return true, false
			}
		}
	}
	if digest == "" {
		// No digest: either no active overtake tool, or a tool that predates the
		// cheap rui_poll key. One module_id read (only on this cold path) tells
		// them apart, so we can notify the Tool tab when its tool goes away.
		id, idKnown := ru.activeOvertakeToolID(0)
		if !idKnown {
			// Contention — can't tell if the tool is gone. Never signal gone
			// on uncertainty (flap loop); skip and let the next tick decide.
			return true, false
		}
		if id == "" {
			// DEBOUNCE: require several consecutive confirmed-absent ticks
			// before telling clients the tool is gone. A single ambiguous
			// answer (a stomped mailbox can also produce an answered error)
			// put clients into a dead "no tool" state mid-session.
			ru.mu.Lock()
			ru.toolGoneStreak++
			confirmed := ru.toolGoneStreak >= 3
			ru.mu.Unlock()
			if !confirmed {
				return true, false
			}
			ru.signalToolGone(ctx, clients)
			return false, false
		}
		ru.mu.Lock()
		ru.toolID = id
		ru.mu.Unlock()
		ru.maybeAnnounceArrival(ctx, clients)
		// Legacy tool without rui_poll → one coalesced full fetch for all.
		if params, hit := ru.fetchAllParams(0, "overtake_dsp"); hit {
			for _, c := range clients {
				ru.writeJSONTry(ctx, c, wsParamUpdate{Type: "param_update", Slot: 0, Params: params})
			}
		}
		return true, false
	}
	ru.maybeAnnounceArrival(ctx, clients)
	rev, on, tick, bpm, devms := parseRuiPoll(digest)
	// rui_play frame (used by BOTH the snapshot path — play-state edges must
	// ride along, snapshots don't carry the on flag — and the playhead path).
	// devms (device-clock ms, playing only) lets the browser time-base
	// corrections independent of delivery latency.
	play := fmt.Sprintf("%d:%d:%d", boolToInt(on), tick, bpm)
	if on && devms > 0 {
		play = fmt.Sprintf("%d:%d:%d:%d", boolToInt(on), tick, bpm, devms)
	}
	playUpdate := wsParamUpdate{Type: "param_update", Slot: 0,
		Params: map[string]string{overtakeParamPrefix + "rui_play": play}}

	// Which clients need the full snapshot (rev changed, or first sync)?
	// A client inside its edit-quiet window is deferred, not served: it is
	// mid-edit, its optimistic UI rejects echoes of its own edits, and echoing
	// a ~150KB snapshot per knob tick is what melted the WiFi link.
	tnow := time.Now()
	needFull := false
	for _, c := range clients {
		c.mu.Lock()
		stale := !c.toolSynced || rev != c.toolLastRev
		quiet := tnow.Before(c.toolQuietUntil)
		c.mu.Unlock()
		if stale && quiet {
			pending = true
		}
		if stale && !quiet {
			needFull = true
		}
	}
	if needFull {
		// Global full-read throttle: a rapid edit stream bumps rev per
		// set_param; without this the kick path does back-to-back 64KB reads
		// + full pushes. Deferred work is picked up by the retry cadence.
		ru.mu.Lock()
		throttled := time.Since(ru.lastToolFull) < 300*time.Millisecond
		if !throttled {
			ru.lastToolFull = tnow
		}
		ru.mu.Unlock()
		if throttled {
			return true, true
		}
		params, hit := ru.fetchAllParams(0, "overtake_dsp") // ONE read, fanned out
		// The shim serves "state" from a worker-maintained cache that may be
		// one rev behind the digest. The blob carries its own rui_rev — sync
		// cursors to what we actually RECEIVED, and if it's older than the
		// digest, keep pending so the retry cadence re-pulls (the shim kicks
		// its cache refresh on the stale read).
		blobRev := rev
		if hit {
			if s, ok := params[overtakeParamPrefix+"rui_rev"]; ok {
				if v, perr := strconv.ParseInt(s, 10, 64); perr == nil {
					blobRev = v
				}
			}
			if blobRev < rev {
				// Stale cache served — re-pull soon. (blobRev > rev just means
				// the blob was serialized after the digest read: fresher, fine.)
				pending = true
			}
		} else {
			pending = true // cold shim cache / busy channel — retry soon
		}
		if hit {
			for _, c := range clients {
				c.mu.Lock()
				stale := !c.toolSynced || rev != c.toolLastRev
				quiet := time.Now().Before(c.toolQuietUntil)
				c.mu.Unlock()
				if !stale {
					continue
				}
				if quiet {
					pending = true // sync right after the quiet window
					continue
				}
				// Non-blocking dispatch: on drop (a write to this client is
				// still in flight) the cursors stay stale, so the next tick
				// retries — a wedged client can't stall the whole fan-out.
				if !ru.writeJSONTry(ctx, c, wsParamUpdate{Type: "param_update", Slot: 0, Params: params}) {
					pending = true
					continue
				}
				c.mu.Lock()
				c.toolSynced = true
				c.toolLastRev = blobRev
				c.toolLastTick = tick
				edge := on != c.toolLastOn
				c.mu.Unlock()
				// A play-STATE edge must ride along with the snapshot: the
				// state blob does NOT carry the on flag (rui_play is the
				// browser's only source of it), and this branch returns before
				// the playhead section — advancing toolLastOn here without
				// sending rui_play would swallow the edge FOREVER (a hardware
				// stop coinciding with a rev bump left the browser playhead
				// free-running indefinitely). Dispatch it; on drop leave the
				// cursor so the playhead section retries within retryInterval.
				if edge {
					if ru.writeJSONTry(ctx, c, playUpdate) {
						c.mu.Lock()
						c.toolLastOn = on
						c.mu.Unlock()
					} else {
						pending = true
					}
				}
			}
		}
		return true, pending
	}

	// No content change → push the playhead. While playing that's the moving
	// tick; a play-STATE edge must also be pushed even when on=false — without
	// the stop edge the browser's animated playhead free-runs long after
	// transport stops (rui_play pushes are its only source of the on flag).
	// Rate-limit moving-playhead pushes per client (~400ms): the browser
	// free-runs its own BPM clock and only needs phase corrections, and the
	// Move's WiFi delivers small frames in bursty clumps — a ~100ms stream
	// congested the link and starved snapshot pushes behind it. Play-state
	// EDGES are exempt (always pushed immediately).
	const playheadMinInterval = 400 * time.Millisecond
	now := time.Now()
	for _, c := range clients {
		c.mu.Lock()
		edge := on != c.toolLastOn
		changed := edge || (on && tick != c.toolLastTick &&
			now.Sub(c.toolPlayAt) >= playheadMinInterval)
		c.mu.Unlock()
		if !changed {
			continue
		}
		if !ru.writeJSONTry(ctx, c, playUpdate) {
			continue // dropped — cursors untouched, next tick retries
		}
		c.mu.Lock()
		c.toolLastOn = on
		c.toolLastTick = tick
		c.toolPlayAt = now
		c.mu.Unlock()
	}
	return on, pending
}

// markToolPresent latches that an overtake tool is currently active, so a later
// transition to "no tool" fires exactly one tool-gone signal. Returns true when
// this call is the not-present -> present EDGE (a fresh arrival).
func (ru *RemoteUI) markToolPresent() bool {
	ru.mu.Lock()
	arrived := !ru.toolPresent
	ru.toolPresent = true
	ru.mu.Unlock()
	return arrived
}

// announceToolArrival is the mirror of signalToolGone: tells subscribed
// Tool-tab clients that an overtake tool has (re)appeared. Without it a Tool
// tab opened BEFORE the tool loads (or across an on-device tool swap) sits on
// "No tool loaded" indefinitely — the browser subscribes exactly once and
// nothing re-announces. Sends tool_info + custom_ui per client (ordered within
// a per-client goroutine) and marks every client unsynced so the ticker's
// normal path fans out a fresh snapshot in the same pass.
// maybeAnnounceArrival consumes the not-present→present edge and announces the
// arrival. If the announce cannot complete (module_id unreadable under
// contention), the edge is UN-latched so the next tick retries — consuming the
// edge and then silently failing left clients in a dead "no tool" state with
// snapshots streaming past them (the "browser never updates" failure).
func (ru *RemoteUI) maybeAnnounceArrival(ctx context.Context, clients []*ruClient) {
	ru.mu.Lock()
	ru.toolGoneStreak = 0 // tool observed present — reset the gone debounce
	ru.mu.Unlock()
	if !ru.markToolPresent() {
		return
	}
	if !ru.announceToolArrival(ctx, clients) {
		ru.mu.Lock()
		ru.toolPresent = false
		ru.mu.Unlock()
	}
}

// announceToolArrival returns false when the announce could not be delivered
// (tool id unreadable) so the caller can retry the arrival edge.
func (ru *RemoteUI) announceToolArrival(ctx context.Context, clients []*ruClient) bool {
	toolID, _ := ru.activeOvertakeToolID(0)
	if toolID == "" {
		return false
	}
	ru.mu.Lock()
	ru.toolID = toolID
	ru.mu.Unlock()
	url := ru.findModuleWebUI(toolID)
	for _, c := range clients {
		c.mu.Lock()
		c.toolSynced = false
		c.mu.Unlock()
		go func(c *ruClient) {
			ru.writeJSON(ctx, c, wsToolInfo{Type: "tool_info", ID: toolID})
			if url != "" {
				ru.sendCustomUI(ctx, c, 0, "tool", url)
			}
		}(c)
	}
	ru.logger.Info("overtake tool arrived — announced to Tool-tab clients", "tool", toolID)
	return true
}

// signalToolGone tells Tool-tab clients (once) that their overtake tool has
// unloaded, so the browser can clear its iframe instead of polling a dead tool
// forever. No-op until an active tool has actually been seen.
func (ru *RemoteUI) signalToolGone(ctx context.Context, clients []*ruClient) {
	ru.mu.Lock()
	was := ru.toolPresent
	ru.toolPresent = false
	ru.toolID = ""
	ru.mu.Unlock()
	if !was {
		return
	}
	for _, c := range clients {
		// Async (must not be dropped, must not stall the ticker on a wedged
		// client); per-client writeMu still serialises with in-flight writes.
		ru.writeJSONAsync(ctx, c, wsToolInfo{Type: "tool_info", ID: ""})
	}
	ru.logger.Info("overtake tool unloaded — signaled Tool-tab clients")
}

// parseRuiPoll parses the overtake tool's cheap "rev:on:tick:bpm[:devms]" poll
// digest. devms (present only while playing) is the module's free-running
// device-clock ms for the tick — forwarded so the browser can time-base
// playhead corrections independent of delivery latency.
func parseRuiPoll(s string) (rev int64, on bool, tick int64, bpm int64, devms int64) {
	p := strings.Split(s, ":")
	if len(p) > 0 {
		rev, _ = strconv.ParseInt(p[0], 10, 64)
	}
	if len(p) > 1 {
		v, _ := strconv.Atoi(p[1])
		on = v != 0
	}
	if len(p) > 2 {
		tick, _ = strconv.ParseInt(p[2], 10, 64)
	}
	if len(p) > 3 {
		bpm, _ = strconv.ParseInt(p[3], 10, 64)
	}
	if len(p) > 4 {
		devms, _ = strconv.ParseInt(p[4], 10, 64)
	}
	return
}

func (ru *RemoteUI) handleSetMasterFxParam(ctx context.Context, c *ruClient, msg wsMessage) {
	if !ru.requireShm(ctx, c) {
		return
	}
	if msg.Key == "" {
		ru.sendError(ctx, c, "set_master_fx_param requires key")
		return
	}
	if reason := moduleLoadRefusal(ru.basePath, msg.Key, msg.Value); reason != "" {
		ru.logger.Warn("set_master_fx_param refused", "key", msg.Key, "value", msg.Value, "reason", reason)
		ru.sendError(ctx, c, "set_master_fx_param refused: "+reason)
		return
	}
	// All master FX params go through slot 0.
	writeAnswered := true
	if err := ru.setParam(0, msg.Key, msg.Value); err != nil {
		ru.logger.Error("set_master_fx_param failed", "key", msg.Key, "err", err)
		if !isModuleLoadKey(msg.Key) || paramSetRefused(err) {
			ru.sendError(ctx, c, "set_master_fx_param failed: "+err.Error())
			return
		}
		writeAnswered = false
	}
	// A module swap on the master bus: wait for the shim's loader to END the
	// load (is_loading / load_error), then re-describe the bus, as for a slot.
	if strings.HasSuffix(msg.Key, ":module") {
		comp := strings.TrimSuffix(msg.Key, ":module")
		want := msg.Value
		go func() {
			r := waitMasterFxLoad(ctx, ru.blockingGet(), comp, want, writeAnswered, defaultLoadWait)
			if r.Outcome == loadCancelled {
				return
			}
			if r.Outcome != loadLanded {
				ru.logger.Warn("remote UI master FX load did not land", "comp", comp,
					"module", want, "outcome", r.Outcome)
				where := "Master FX " + strings.TrimPrefix(comp, "master_fx:fx")
				ru.sendError(ctx, c, loadFailureMessage(where, masterFxModuleID(want), r))
			}
			for _, mc := range ru.masterFxSubscribedClients() {
				ru.handleSubscribeMasterFx(ctx, mc)
			}
		}()
	}
}

// slotFromMsg returns the slot number, defaulting to 0.
func (ru *RemoteUI) slotFromMsg(msg wsMessage) uint8 {
	if msg.Slot != nil {
		return *msg.Slot
	}
	return 0
}

// ---------------------------------------------------------------------------
// Outbound helpers
// ---------------------------------------------------------------------------

// sendSlotInfo walks the slot's listing once, tells the client, and returns
// the listing so the caller works from the same answer. A read that did not
// complete is sent as Unknown, never as an empty position.
func (ru *RemoteUI) sendSlotInfo(ctx context.Context, c *ruClient, slot uint8) slotChain {
	ch := ru.walkSlot(ru.blockingGet(), slot)
	ru.writeJSON(ctx, c, slotInfoFrom(slot, ch))
	return ch
}

// masterFxModuleID turns what the shim stores for a Master FX position into a
// module id.
//
// A chain slot's "<comp>_module" holds an id ("4k-eq"), but a Master FX
// position is loaded by PATH — shadow_master_fx_slot_load takes a dsp path —
// and reading the key back returns that path. So the same module is "4k-eq" on
// a track and "/data/UserData/schwung/modules/audio_fx/4k-eq/4k-eq.so" on the
// master bus, which is why findModuleWebUI found nothing here and why the tab
// labelled the position with a .so path.
//
// The id is the directory the dsp lives in, which is how every module is laid
// out. A value with no separator is passed through unchanged, so this keeps
// working if the shim ever stores an id.
func masterFxModuleID(v string) string {
	if v == "" || !strings.ContainsAny(v, "/") {
		return v
	}
	return filepath.Base(filepath.Dir(v))
}

// sendMasterFxInfo reads the master bus listing (one read), tells the
// client, and returns it.
func (ru *RemoteUI) sendMasterFxInfo(ctx context.Context, c *ruClient) masterFxChain {
	m := readMasterFxChain(ru.blockingGet())
	ru.writeJSON(ctx, c, masterFxInfoFrom(m))
	return m
}

func (ru *RemoteUI) sendHierarchy(ctx context.Context, c *ruClient, slot uint8, component string) {
	raw := ru.getParamWithRetry(slot, component+":ui_hierarchy", 3)
	if raw == "" {
		raw = "{}"
	}
	var js json.RawMessage
	if json.Unmarshal([]byte(raw), &js) != nil {
		js = json.RawMessage(`{}`)
	} else {
		js = json.RawMessage(raw)
	}
	ru.writeJSON(ctx, c, wsHierarchy{Type: "hierarchy", Slot: slot, Component: component, Data: js})
}

func (ru *RemoteUI) sendChainParams(ctx context.Context, c *ruClient, slot uint8, component string) {
	raw := ru.getParamWithRetry(slot, component+":chain_params", 3)
	if raw == "" {
		raw = "[]"
	}
	var js json.RawMessage
	if json.Unmarshal([]byte(raw), &js) != nil {
		js = json.RawMessage(`[]`)
	} else {
		js = json.RawMessage(raw)
	}
	ru.writeJSON(ctx, c, wsChainParams{Type: "chain_params", Slot: slot, Component: component, Data: js})
}

// getParamWithRetry retries GetParam up to maxRetries times with a short delay.
// Handles large responses (chain_params, ui_hierarchy) that may timeout on first attempt.
func (ru *RemoteUI) getParamWithRetry(slot uint8, key string, maxRetries int) string {
	for i := 0; i < maxRetries; i++ {
		raw, err := ru.shm.GetParam(slot, key)
		if err == nil && raw != "" {
			return raw
		}
		if i < maxRetries-1 {
			ru.logger.Debug("getParam retry", "slot", slot, "key", key, "attempt", i+1, "err", err)
			time.Sleep(100 * time.Millisecond)
		}
	}
	ru.logger.Debug("getParam failed after retries", "slot", slot, "key", key)
	return ""
}

// findModuleWebUI checks if a module has a web_ui.html file and returns its
// URL path (e.g. "/api/remote-ui/module-assets/braids/web_ui.html"), or "".
//
// The directory list comes from moduleInstallDirs (payload_paths.go), which is
// derived from the range of getInstallSubdir. This file used to carry its own
// copy, and that copy had drifted: it omitted "utilities" and "other", so a
// module installed with component_type "utility" -- or with none at all -- had
// a Remote UI that simply never appeared, with nothing logged.
func (ru *RemoteUI) findModuleWebUI(moduleID string) string {
	if ru.basePath == "" || moduleID == "" {
		return ""
	}
	for _, dir := range moduleInstallDirs(ru.basePath) {
		candidate := filepath.Join(dir, moduleID, "web_ui.html")
		if _, err := os.Stat(candidate); err == nil {
			return "/api/remote-ui/module-assets/" + moduleID + "/web_ui.html"
		}
	}
	return ""
}

// sendCustomUI notifies a client that a module has a custom web UI.
func (ru *RemoteUI) sendCustomUI(ctx context.Context, c *ruClient, slot uint8, component, url string) {
	ru.writeJSON(ctx, c, wsCustomUI{Type: "custom_ui", Slot: slot, Component: component, URL: url})
}

func (ru *RemoteUI) sendError(ctx context.Context, c *ruClient, message string) {
	ru.writeJSON(ctx, c, wsError{Type: "error", Message: message})
}

func (ru *RemoteUI) writeJSON(ctx context.Context, c *ruClient, v any) {
	c.writeMu.Lock()
	defer c.writeMu.Unlock()
	ctx, cancel := context.WithTimeout(ctx, 5*time.Second)
	defer cancel()
	if err := wsjson.Write(ctx, c.conn, v); err != nil {
		ru.logger.Debug("ws write failed", "err", err)
	}
}

// writeJSONTry dispatches the write in its own goroutine if no write to this
// client is already in flight, and reports false (dropped) otherwise. Used by
// the periodic fan-out loops (tool ticker, notify drain, backstop): every
// update they push is an ABSOLUTE value, so dropping one while the previous
// write is still stuck is correct — the caller skips its cursor update and the
// next tick re-pushes. A wedged client can neither stall the calling loop nor
// accumulate blocked goroutines (at most one in flight per client).
func (ru *RemoteUI) writeJSONTry(ctx context.Context, c *ruClient, v any) bool {
	if !c.writeMu.TryLock() {
		return false
	}
	go func() {
		defer c.writeMu.Unlock()
		wctx, cancel := context.WithTimeout(ctx, 5*time.Second)
		defer cancel()
		if err := wsjson.Write(wctx, c.conn, v); err != nil {
			ru.logger.Debug("ws write failed", "err", err)
		}
	}()
	return true
}

// writeJSONAsync queues the write in its own goroutine (serialised per client
// by writeMu). For one-shot messages that must not be dropped (tool_info) but
// must not stall the calling loop either.
func (ru *RemoteUI) writeJSONAsync(ctx context.Context, c *ruClient, v any) {
	go ru.writeJSON(ctx, c, v)
}

// ---------------------------------------------------------------------------
// Poll loop — fetches params for subscribed slots and pushes diffs
// ---------------------------------------------------------------------------

// notifyLoop reads the param change notify ring from the shim and pushes
// updates to subscribed WebSocket clients. Runs at ~5ms interval for
// near-instant hardware knob → browser updates.
func (ru *RemoteUI) notifyLoop(ctx context.Context) {
	ticker := time.NewTicker(5 * time.Millisecond)
	defer ticker.Stop()

	// When a component's preset (list_param) changes, the notify ring only
	// carries the numeric index — not the new preset's param VALUES or its name
	// string. So we re-push that component's full state (+ preset-browser
	// params). Throttled per slot (leading edge fires immediately; trailing
	// change still lands after the throttle) so quick preset scrolling doesn't
	// flood the shared param channel and stall sync.
	const presetResendThrottle = 120 * time.Millisecond
	lastResend := make(map[uint8]time.Time)
	pendingResend := make(map[uint8]map[string]bool) // slot -> comp -> needs full re-send
	lastPreset := make(map[uint8]map[string]string)  // slot -> comp -> last preset value seen
	// Master FX lives at slot 0 but is delivered to a separate subscription
	// (masterFxSub), so it gets its own pending set + throttle keyed by comp
	// ("master_fx:fxN") rather than sharing the chain-slot maps above.
	var lastResendMasterFx time.Time
	pendingMasterFxResend := make(map[string]bool) // comp -> needs full re-send
	// A change to ANY of a component's params can move its derived viz.extra
	// keys, and no write ever names those — see pushExtraKeys. Collected here
	// and flushed on their own throttle, because they are what a custom panel
	// draws with.
	pendingExtras := make(map[uint8]map[string]bool) // slot -> comp -> extras stale

	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
		}

		ring := ru.ensureNotifyRing()
		if ring == nil {
			continue
		}

		changes := ring.Drain()
		if len(changes) == 0 && len(pendingResend) == 0 && len(pendingMasterFxResend) == 0 &&
			len(pendingExtras) == 0 {
			continue
		}

		// Snapshot subscribers once per active tick.
		ru.mu.Lock()
		clients := make([]*ruClient, 0, len(ru.clients))
		for c := range ru.clients {
			clients = append(clients, c)
		}
		ru.mu.Unlock()

		if len(changes) > 0 {
			// Group changes by slot, splitting master FX keys (slot 0,
			// "master_fx:" prefix) into their own bucket so master-FX-only
			// subscribers receive them without needing a slot 0 subscription.
			slotChanges := make(map[uint8]map[string]string)
			masterFxChanges := make(map[string]string)
			for _, c := range changes {
				if c.Slot == 0 && c.Key == overtakeParamPrefix+"rui_poll" {
					// F4 push: the shim probes the overtake tool's rui_poll
					// digest and pushes changes here. Don't forward raw —
					// kick the tool ticker (sole driver of tool cursors)
					// with the digest; replace any pending kick with the
					// newer one.
					ru.mu.Lock()
					ru.lastToolNotify = time.Now()
					ru.mu.Unlock()
					select {
					case ru.toolKick <- c.Value:
					default:
						select {
						case <-ru.toolKick:
						default:
						}
						select {
						case ru.toolKick <- c.Value:
						default:
						}
					}
					continue
				}
				if c.Slot == 0 && strings.HasPrefix(c.Key, "master_fx:") {
					masterFxChanges[c.Key] = c.Value
					// A device-initiated master-FX preset load reshuffles every
					// param internally; the notify ring carries only the index,
					// so mark the comp ("master_fx:fxN") for a full re-send.
					if i := strings.LastIndex(c.Key, ":"); i >= 0 && c.Key[i+1:] == "preset" {
						pendingMasterFxResend[c.Key[:i]] = true
					}
					continue
				}
				m, ok := slotChanges[c.Slot]
				if !ok {
					m = make(map[string]string)
					slotChanges[c.Slot] = m
				}
				m[c.Key] = c.Value
				if i := strings.Index(c.Key, ":"); i > 0 && isChainComponent(c.Key[:i]) {
					if pendingExtras[c.Slot] == nil {
						pendingExtras[c.Slot] = make(map[string]bool)
					}
					pendingExtras[c.Slot][c.Key[:i]] = true
				}
				if i := strings.LastIndex(c.Key, ":"); i >= 0 && c.Key[i+1:] == "preset" {
					// Only re-push full state when the preset VALUE actually
					// changed. Some modules (e.g. jv880) re-assert preset on the
					// notify ring without a real change; without this guard each
					// such notification triggers a full N-param re-fetch, which
					// floods the channel and makes sync feel inconsistent.
					comp := c.Key[:i]
					if lastPreset[c.Slot] == nil {
						lastPreset[c.Slot] = make(map[string]string)
					}
					if prev, seen := lastPreset[c.Slot][comp]; !seen || prev != c.Value {
						lastPreset[c.Slot][comp] = c.Value
						if pendingResend[c.Slot] == nil {
							pendingResend[c.Slot] = make(map[string]bool)
						}
						pendingResend[c.Slot][comp] = true
					}
				}
			}

			// Non-blocking dispatch (writeJSONTry): these are absolute values
			// re-pushed on every change, so dropping one for a client whose
			// previous write is still in flight is safe — and one wedged
			// client can no longer stall this 5ms drain loop for up to the
			// write timeout (which overflowed the 64-entry shim ring and
			// dropped everyone's live knob updates).
			for slot, params := range slotChanges {
				update := wsParamUpdate{Type: "param_update", Slot: slot, Params: params}
				for _, c := range clients {
					c.mu.Lock()
					subscribed := c.subs[slot]
					c.mu.Unlock()
					if subscribed {
						ru.writeJSONTry(ctx, c, update)
					}
				}
			}

			if len(masterFxChanges) > 0 {
				update := wsParamUpdate{Type: "param_update", Slot: 0, Params: masterFxChanges}
				for _, c := range clients {
					c.mu.Lock()
					subscribed := c.masterFxSub
					c.mu.Unlock()
					if subscribed {
						ru.writeJSONTry(ctx, c, update)
					}
				}
			}
		}

		// Flush the derived values. Cheap (one read per declared extra key, and
		// most components declare none), so this runs on its own short throttle
		// rather than sharing the preset re-send's — a panel drawing a picture
		// from `prog` is the thing the user is looking at while they turn the
		// jog, and 150ms is the difference between "it follows" and "it lags".
		if len(pendingExtras) > 0 {
			for slot, comps := range pendingExtras {
				subs := ru.subscribedClients(slot)
				if len(subs) == 0 {
					delete(pendingExtras, slot)
					continue // nobody is looking: never touch the param channel
				}
				for comp := range comps {
					// The gate is shared with the heartbeat, so the two can
					// never have a push of the same component in flight at
					// once — see extrasGate. A component still inside the
					// throttle stays pending and goes on the next drain.
					if !ru.extrasGate(slot, comp, extrasRefreshThrottle) {
						continue
					}
					delete(comps, comp)
					go ru.pushExtraKeys(ctx, slot, comp, subs)
				}
				if len(comps) == 0 {
					delete(pendingExtras, slot)
				}
			}
		}

		// Flush throttled full-state re-sends for components whose preset
		// changed. sendInitialParamValues pushes name/count + every value, so
		// the browser's knobs/sliders catch up to the new preset.
		//
		// The send is offloaded to a goroutine: for a param-heavy module
		// without the :state fast path, sendInitialParamValues sleeps ~20ms
		// per 8 params (hundreds of ms total). Running it inline would block
		// this 5ms drain loop, overflowing the 64-entry shim ring and dropping
		// live knob updates. The throttle keys off dispatch time (lastResend
		// set before launch), so rapid preset scrolling still coalesces.
		if len(pendingResend) > 0 {
			now := time.Now()
			for slot, comps := range pendingResend {
				if now.Sub(lastResend[slot]) < presetResendThrottle {
					continue
				}
				lastResend[slot] = now
				delete(pendingResend, slot)
				// Coalesce the re-fetch: snapshot subscribers + comps, then read
				// shm once per comp and fan out to all of them (cdbc123d), while
				// keeping upstream's goroutine offload so the 5ms drain loop never
				// blocks on a param-heavy module's sendInitialParamValues.
				subs := ru.subscribedClients(slot)
				compList := make([]string, 0, len(comps))
				for comp := range comps {
					compList = append(compList, comp)
				}
				go func(slot uint8, comps []string, subs []*ruClient) {
					for _, comp := range comps {
						ru.broadcastInitialParamValues(ctx, slot, comp, subs)
					}
				}(slot, compList, subs)
			}
		}

		// Same treatment for master-FX preset changes, delivered to the
		// separate master-FX subscription and throttled independently.
		if len(pendingMasterFxResend) > 0 {
			now := time.Now()
			if now.Sub(lastResendMasterFx) >= presetResendThrottle {
				lastResendMasterFx = now
				compList := make([]string, 0, len(pendingMasterFxResend))
				for comp := range pendingMasterFxResend {
					compList = append(compList, comp)
				}
				pendingMasterFxResend = make(map[string]bool)
				go func(comps []string) {
					for _, comp := range comps {
						for _, c := range ru.masterFxSubscribedClients() {
							ru.sendInitialParamValues(ctx, c, 0, comp)
						}
					}
				}(compList)
			}
		}
	}
}

// ensureNotifyRing attempts to open the notify ring if not yet connected.
func (ru *RemoteUI) ensureNotifyRing() *ShmWebParamNotifyRing {
	if ru.notifyRing != nil {
		return ru.notifyRing
	}
	ring := OpenShmWebParamNotifyRing()
	if ring != nil {
		ru.notifyRing = ring
		ru.logger.Info("web param notify ring: connected (lazy)")
	}
	return ru.notifyRing
}

func (ru *RemoteUI) pollLoop(ctx context.Context) {
	// Slow poll — only checks module/hierarchy changes, NOT individual params.
	// Param values come via the notify ring (notifyLoop at 5ms).
	ticker := time.NewTicker(2 * time.Second)
	defer ticker.Stop()

	caches := make(map[uint8]*slotCache) // slot -> cache
	var masterFxCache *slotCache

	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
		}

		// Try to connect shared memory if not yet available.
		if ru.ensureShm() == nil {
			continue
		}

		// Determine which slots have at least one subscriber.
		activeSlots, hasMasterFxSubs := ru.activeSlotsAndMasterFx()

		for _, slot := range activeSlots {
			cache, ok := caches[slot]
			if !ok {
				cache = &slotCache{
					params:      make(map[string]string),
					hierarchies: make(map[string]string),
					modules:     make(map[string]string),
				}
				caches[slot] = cache
			}
			ru.pollSlot(ctx, slot, cache)
		}

		if hasMasterFxSubs {
			if masterFxCache == nil {
				masterFxCache = &slotCache{
					params:      make(map[string]string),
					hierarchies: make(map[string]string),
					modules:     make(map[string]string),
				}
			}
			ru.pollMasterFx(ctx, masterFxCache)
		}
	}
}

// activeSlotsAndMasterFx returns a deduplicated list of slots with subscribers
// and whether any client is subscribed to master FX.
func (ru *RemoteUI) activeSlotsAndMasterFx() ([]uint8, bool) {
	ru.mu.Lock()
	defer ru.mu.Unlock()

	seen := make(map[uint8]bool)
	hasMasterFx := false
	for c := range ru.clients {
		c.mu.Lock()
		for s := range c.subs {
			seen[s] = true
		}
		if c.masterFxSub {
			hasMasterFx = true
		}
		c.mu.Unlock()
	}

	slots := make([]uint8, 0, len(seen))
	for s := range seen {
		slots = append(slots, s)
	}
	return slots, hasMasterFx
}

// chainParam is the minimal structure we parse from chain_params JSON.
type chainParam struct {
	Key string `json:"key"`
	// A widget may NAME a value that owns no cell — `viz.extra_keys` (see
	// docs/PARAM_PAGES.md). The knob grid has always read these; the Remote
	// UI never did, so a module whose panel is driven by one went BLIND in
	// the browser while working perfectly on the device. Stacks is the case:
	// its whole progression arrives as the extra key "prog", so the browser
	// panel drew no chord slots and no add button — with nothing to say why,
	// because an unfetched key is indistinguishable from an empty one.
	Viz vizDecl `json:"viz"`
	// An `as_page` canvas param declares its extras on the param itself, not
	// under viz (page_plan.mjs declaredCanvasExtraKeys). Same cap, same reads.
	ExtraKeys      []string `json:"extra_keys"`
	ExtraKeysCamel []string `json:"extraKeys"`
}

// vizDecl is the part of a param's `viz` the manager reads. `viz` is NOT
// always an object: `"viz": false` turns a cell's widget off (9W9 and dr32
// ship it), and as a plain struct field that one bool failed json.Unmarshal
// for the WHOLE array — the component read as declaring nothing, so the
// Remote UI fetched no values and every control sat at 0. Anything but an
// object is "no extras", never an error.
type vizDecl struct {
	ExtraKeys      []string `json:"extra_keys"`
	ExtraKeysCamel []string `json:"extraKeys"`
}

func (v *vizDecl) UnmarshalJSON(b []byte) error {
	type plain vizDecl
	var p plain
	if json.Unmarshal(b, &p) != nil {
		*v = vizDecl{}
		return nil
	}
	*v = vizDecl(p)
	return nil
}

// maxDeclaredExtraKeys is viz.mjs's MAX_DECLARED_EXTRA_KEYS, applied per
// declaration exactly as the device applies it: the first four distinct names,
// and the rest are ignored. The device cap is what bounds the read budget; a
// browser reading more than the device would make an over-declared module cost
// more here than on the hardware. remote_ui_extras_test.go pins the two values
// together.
const maxDeclaredExtraKeys = 4

// maxRemoteExtraKeys bounds the union across a whole component. The device
// only reads the extras of the page on screen; this path reads every page's
// at once, twice a second, so it needs a ceiling of its own.
const maxRemoteExtraKeys = 16

// capExtraKeys is the device's declaredExtraKeys/declaredCanvasExtraKeys:
// distinct, non-empty, first four.
func capExtraKeys(raw []string) []string {
	var out []string
	for _, k := range raw {
		if k == "" || containsString(out, k) {
			continue
		}
		out = append(out, k)
		if len(out) >= maxDeclaredExtraKeys {
			break
		}
	}
	return out
}

func containsString(list []string, s string) bool {
	for _, v := range list {
		if v == s {
			return true
		}
	}
	return false
}

// declaredExtraKeysOf returns what one param declares, preferring the
// snake_case spelling when present as the device does (`v.extra_keys ||
// v.extraKeys`), from both places a declaration may live.
func (p chainParam) declaredExtraKeys() [][]string {
	pick := func(snake, camel []string) []string {
		if snake != nil {
			return snake
		}
		return camel
	}
	return [][]string{
		capExtraKeys(pick(p.Viz.ExtraKeys, p.Viz.ExtraKeysCamel)),
		capExtraKeys(pick(p.ExtraKeys, p.ExtraKeysCamel)),
	}
}

// extraKeysOf collects the distinct extra keys named across a component's
// chain_params, in declaration order, minus any key that already has a param
// of its own (those are fetched by the main loop), capped at
// maxRemoteExtraKeys.
func extraKeysOf(params []chainParam) []string {
	declared := make(map[string]bool, len(params))
	for _, p := range params {
		if p.Key != "" {
			declared[p.Key] = true
		}
	}
	seen := make(map[string]bool)
	var out []string
	for _, p := range params {
		for _, list := range p.declaredExtraKeys() {
			for _, k := range list {
				if declared[k] || seen[k] {
					continue
				}
				if len(out) >= maxRemoteExtraKeys {
					return out
				}
				seen[k] = true
				out = append(out, k)
			}
		}
	}
	return out
}

// fetchChainParams reads and parses a component's chain_params declaration.
func (ru *RemoteUI) fetchChainParams(slot uint8, comp string) []chainParam {
	params, _ := ru.readChainParams(slot, comp)
	return params
}

// readChainParams is fetchChainParams that also says whether the answer is
// DEFINITIVE — the read completed and parsed to a declaration. A failed read,
// an empty answer (a module still loading serves "") and a truncated document
// all return false: none of them is news about what the module declares.
func (ru *RemoteUI) readChainParams(slot uint8, comp string) ([]chainParam, bool) {
	raw, err := ru.shm.GetParam(slot, comp+":chain_params")
	return parseChainParams(raw, err)
}

func parseChainParams(raw string, err error) ([]chainParam, bool) {
	if err != nil || raw == "" {
		return nil, false
	}
	// Parse the array, then each entry on its own: one entry the struct cannot
	// hold must cost that entry, not the declaration. A document that is not an
	// array at all (truncated at the buffer cap) is still not an answer.
	var entries []json.RawMessage
	if json.Unmarshal([]byte(raw), &entries) != nil {
		return nil, false
	}
	params := make([]chainParam, 0, len(entries))
	for _, e := range entries {
		var p chainParam
		if json.Unmarshal(e, &p) != nil {
			continue
		}
		params = append(params, p)
	}
	return params, true
}

// stateCoversParams reports whether a "state" snapshot is actually a map of
// THIS component's parameters.
//
// The fast path's only test used to be that state started with "{", i.e. that
// it parsed as a JSON object — and a module's state is an OPAQUE save blob
// that is perfectly entitled to be an object without being a param map.
// A module returning {"s": "v6|9|2|..."} — one key, the whole module packed
// into a string — parsed, so the fast path "succeeded", pushed the single key
// midi_fx1:s, AND RETURNED, skipping the sweep that fetches the real params.
// The browser therefore had no values at all; its controls fell back to their
// range minimums, which reads as "the values are wrong" rather than "the
// values were never sent", and selecting another item changed nothing because
// the refetch took the same path.
//
// A real param map contains at least one key the component declares. An
// undeclarable component (no chain_params) can't be checked, so it keeps the
// old behaviour rather than losing the fast path.
func stateCoversParams(values map[string]string, comp string, params []chainParam) bool {
	if len(params) == 0 {
		return true
	}
	for _, p := range params {
		if p.Key == "" {
			continue
		}
		if _, ok := values[comp+":"+p.Key]; ok {
			return true
		}
	}
	return false
}

// fetchExtraKeysFrom reads the values of the viz.extra_keys named by a
// component's chain_params. Split from extraKeysOf so the caller that already
// parsed chain_params does not read them twice.
func (ru *RemoteUI) fetchExtraKeysFrom(slot uint8, comp string, params []chainParam) map[string]string {
	extras := extraKeysOf(params)
	if len(extras) == 0 {
		return nil
	}
	out := make(map[string]string, len(extras))
	for _, k := range extras {
		fullKey := comp + ":" + k
		val, err := ru.shm.GetParam(slot, fullKey)
		if err != nil {
			continue
		}
		out[fullKey] = val
	}
	return out
}

// extrasRefreshThrottle bounds how often a component's viz.extra_keys are
// re-read because something CHANGED THEM FROM THE DEVICE. A jog spin is a
// stream of writes; this makes it a stream of ~6 reads a second rather than
// one per detent, and the device UI is using the same channel.
const extrasRefreshThrottle = 150 * time.Millisecond

// declaredExtraKeys answers "what does this component publish that has no cell
// of its own", from a per-component cache.
//
// The list is a property of the loaded MODULE, not of its state, so re-reading
// chain_params for it on every change would double the cost of the one thing
// this path exists to keep cheap. invalidateExtraKeys drops the entry when the
// slot poller sees the component's module change, which is the only event that
// can make a DEFINITIVE answer wrong.
//
// A non-definitive answer — the read timed out, or the module is still loading
// and serves "" — is cached only for extrasRetryInterval. Caching it like the
// real thing turned one busy frame into "this module declares nothing" until
// the module was swapped: the pump went silent for the session, and the poller's
// invalidation, which runs the moment the module id appears, is exactly when a
// loading module cannot answer yet.
func (ru *RemoteUI) declaredExtraKeys(slot uint8, comp string) []string {
	k := fmt.Sprintf("%d|%s", slot, comp)
	now := time.Now()

	ru.extrasMu.Lock()
	if e, ok := ru.extrasKeys[k]; ok && e.fresh(now) {
		ru.extrasMu.Unlock()
		return e.keys
	}
	ru.extrasMu.Unlock()

	params, definitive := ru.readChainParams(slot, comp)
	e := extrasDecl{keys: extraKeysOf(params), definitive: definitive, at: now}

	ru.extrasMu.Lock()
	if ru.extrasKeys == nil {
		ru.extrasKeys = make(map[string]extrasDecl)
	}
	// Cache the empty answer too: most components declare no extra keys, and
	// re-asking them on every change is exactly the flood this avoids.
	ru.extrasKeys[k] = e
	ru.extrasMu.Unlock()
	return e.keys
}

// extrasRetryInterval is how long a NON-definitive declaration is believed.
const extrasRetryInterval = 5 * time.Second

// extrasDecl is one cached answer to "which extra keys does this declare".
type extrasDecl struct {
	keys       []string
	definitive bool
	at         time.Time
}

func (e extrasDecl) fresh(now time.Time) bool {
	return e.definitive || now.Sub(e.at) < extrasRetryInterval
}

func (ru *RemoteUI) invalidateExtraKeys(slot uint8, comp string) {
	ru.extrasMu.Lock()
	defer ru.extrasMu.Unlock()
	delete(ru.extrasKeys, fmt.Sprintf("%d|%s", slot, comp))
	// The last-sent values belonged to the previous module.
	prefix := fmt.Sprintf("%d|%s:", slot, comp)
	for vk := range ru.extrasValue {
		if strings.HasPrefix(vk, prefix) {
			delete(ru.extrasValue, vk)
		}
	}
}

// pushExtraKeys re-reads a component's viz.extra_keys and pushes them to the
// given subscribers.
//
// WHY THE NOTIFY RING IS NOT ENOUGH ON ITS OWN. The ring carries the key that
// was WRITTEN. An extra key is DERIVED — stacks publishes its whole
// progression as `prog`, computed from the edit that just landed — so no write
// ever names it and it was never re-read outside an initial value send. The
// visible result: turn the jog on the device and the browser's chord strip,
// piano roll and playhead sat on the state they had when the tab was opened,
// while the ordinary controls beside them updated correctly.
func (ru *RemoteUI) pushExtraKeys(ctx context.Context, slot uint8, comp string, clients []*ruClient) {
	defer ru.extrasDone(slot, comp)
	if len(clients) == 0 {
		return
	}
	keys := ru.declaredExtraKeys(slot, comp)
	if len(keys) == 0 {
		return
	}
	out := make(map[string]string, len(keys))
	for _, k := range keys {
		fullKey := comp + ":" + k
		val, err := ru.shm.GetParam(slot, fullKey)
		if err != nil {
			continue
		}
		// Send only what MOVED. The heartbeat below asks twice a second
		// whether the transport is running; a progression that has not
		// changed must not become 2 messages a second on the wire.
		vk := fmt.Sprintf("%d|%s", slot, fullKey)
		ru.extrasMu.Lock()
		same := ru.extrasValue != nil && ru.extrasValue[vk] == val
		if !same {
			if ru.extrasValue == nil {
				ru.extrasValue = make(map[string]string)
			}
			ru.extrasValue[vk] = val
		}
		ru.extrasMu.Unlock()
		if !same {
			out[fullKey] = val
		}
	}
	if len(out) == 0 {
		return
	}
	update := wsParamUpdate{Type: "param_update", Slot: slot, Params: out}
	for _, c := range clients {
		ru.writeJSONTry(ctx, c, update)
	}
}

// extrasGate answers whether a push for this component may START now: not
// sooner than minInterval since the last one, and never while one is still in
// flight.
//
// The in-flight half is not belt-and-braces. Two overlapping pushes read the
// same keys and answer in whatever order the param channel serves them, so the
// browser can receive an OLDER progression after a newer one — which presents
// as a playhead that jumps backwards and a transport that flickers between
// running and stopped, i.e. as a module misbehaving rather than as a manager
// racing itself.
func (ru *RemoteUI) extrasGate(slot uint8, comp string, minInterval time.Duration) bool {
	k := fmt.Sprintf("%d|%s", slot, comp)
	now := time.Now()

	ru.extrasMu.Lock()
	defer ru.extrasMu.Unlock()
	if ru.extrasBusy[k] {
		return false
	}
	if last, ok := ru.extrasLast[k]; ok && now.Sub(last) < minInterval {
		return false
	}
	if ru.extrasLast == nil {
		ru.extrasLast = make(map[string]time.Time)
	}
	if ru.extrasBusy == nil {
		ru.extrasBusy = make(map[string]bool)
	}
	ru.extrasLast[k] = now
	ru.extrasBusy[k] = true
	return true
}

func (ru *RemoteUI) extrasDone(slot uint8, comp string) {
	ru.extrasMu.Lock()
	defer ru.extrasMu.Unlock()
	delete(ru.extrasBusy, fmt.Sprintf("%d|%s", slot, comp))
}

// extrasHeartbeatMs is the SLOW ask, for the changes that no write announces.
//
// The change-driven push above covers edits, because an edit is a param write.
// It cannot cover the TRANSPORT: press play on the Move and the module starts
// running with nothing written anywhere, so the browser's playhead sat still
// and its live dot stayed dark while the device was audibly playing. The same
// is true of anything a worker thread finishes.
//
// 500ms is ~6 reads a second on the shared param channel while a panel with
// extra keys is open, and nothing at all when none is. Only values that
// actually moved are sent.
const extrasHeartbeat = 500 * time.Millisecond

func (ru *RemoteUI) extrasHeartbeatLoop(ctx context.Context) {
	ticker := time.NewTicker(extrasHeartbeat)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
		}
		if ru.ensureShm() == nil {
			continue
		}
		for slot := uint8(0); slot < 4; slot++ {
			subs := ru.subscribedClients(slot)
			if len(subs) == 0 {
				continue // nobody is looking: never touch the param channel
			}
			for _, comp := range ru.loadedSlotComps(slot) {
				if len(ru.declaredExtraKeys(slot, comp)) == 0 {
					continue
				}
				if !ru.extrasGate(slot, comp, extrasHeartbeat) {
					continue
				}
				go ru.pushExtraKeys(ctx, slot, comp, subs)
			}
		}
	}
}

// pollSlot checks for module/hierarchy changes only (infrequent).
// Param value updates come via the notify ring — NO per-param polling here,
// which was starving shadow_ui.js of the shared param channel.
func (ru *RemoteUI) pollSlot(ctx context.Context, slot uint8, cache *slotCache) {
	// One listing walk: synth_module, the two counts, and only the positions
	// they name. A section that was not read keeps its cached state.
	ch := ru.walkSlot(ru.tryGet(), slot)

	// Every component the listing names plus every one cached -- a position
	// that has gone (a removed last FX) is a change too.
	comps := []string{"synth"}
	for i := range ch.MidiFX {
		comps = append(comps, "midi_fx"+strconv.Itoa(i+1))
	}
	for i := range ch.FX {
		comps = append(comps, "fx"+strconv.Itoa(i+1))
	}
	for comp := range cache.modules {
		if !containsString(comps, comp) {
			comps = append(comps, comp)
		}
	}

	var changed []string
	for _, comp := range comps {
		modID, known := ch.moduleOf(comp)
		if !known {
			continue // not read this tick — don't change state
		}
		if prev, ok := cache.modules[comp]; !ok || prev != modID {
			cache.modules[comp] = modID
			// A different module declares different extra keys — the one event
			// that can make the cached list wrong.
			ru.invalidateExtraKeys(slot, comp)
			changed = append(changed, comp)
		}
	}
	if len(changed) > 0 {
		// Built from the listing just read: no second walk per client.
		info := slotInfoFrom(slot, ch)
		for _, c := range ru.subscribedClients(slot) {
			ru.writeJSON(ctx, c, info)
		}
		for _, comp := range changed {
			modID := cache.modules[comp]
			if modID == "" {
				delete(cache.hierarchies, comp)
				continue
			}
			if url := ru.findModuleWebUI(modID); url != "" {
				ru.broadcastCustomUI(ctx, slot, comp, url)
			}
			ru.broadcastHierarchy(ctx, slot, comp)
			ru.broadcastChainParams(ctx, slot, comp)
		}
	}

	// Detect hierarchy changes (dynamic modules like JV-880).
	for _, comp := range ch.loaded() {
		hierJSON, ok, _ := ru.shm.TryGetParam(slot, comp+":ui_hierarchy")
		if ok && hierJSON != "" {
			if prev, exists := cache.hierarchies[comp]; !exists || prev != hierJSON {
				cache.hierarchies[comp] = hierJSON
				ru.broadcastHierarchy(ctx, slot, comp)
			}
		}
	}
}

// broadcastHierarchy sends hierarchy for a component to all subscribers of a slot.
func (ru *RemoteUI) broadcastHierarchy(ctx context.Context, slot uint8, component string) {
	for _, c := range ru.subscribedClients(slot) {
		ru.sendHierarchy(ctx, c, slot, component)
	}
}

// broadcastCustomUI sends custom_ui to all subscribers of a slot.
func (ru *RemoteUI) broadcastCustomUI(ctx context.Context, slot uint8, component, url string) {
	for _, c := range ru.subscribedClients(slot) {
		ru.sendCustomUI(ctx, c, slot, component, url)
	}
}

// broadcastChainParams sends chain_params for a component to all subscribers of a slot.
func (ru *RemoteUI) broadcastChainParams(ctx context.Context, slot uint8, component string) {
	for _, c := range ru.subscribedClients(slot) {
		ru.sendChainParams(ctx, c, slot, component)
	}
}

// pollMasterFx checks for module/hierarchy changes only (no per-param polling).
// The bus listing is ONE read (master_fx:modules); a failed one changes
// nothing this tick.
func (ru *RemoteUI) pollMasterFx(ctx context.Context, cache *slotCache) {
	m := readMasterFxChain(ru.tryGet())
	if !m.Known {
		// Mutex busy or a transient shm read error (e.g. shadow_param timeout
		// under load). Without this guard an unread bus is mistaken for an
		// empty one and we broadcast "no effects loaded", then restore it the
		// next tick (visible flicker). Skip tick.
		return
	}

	var changed []string
	for i, modID := range m.Modules {
		compName := masterFxComp(i + 1)
		if prev, exists := cache.modules[compName]; !exists || prev != modID {
			cache.modules[compName] = modID
			changed = append(changed, compName)
		}
	}
	if len(changed) > 0 {
		info := masterFxInfoFrom(m)
		for _, c := range ru.masterFxSubscribedClients() {
			ru.writeJSON(ctx, c, info)
		}
		for _, compName := range changed {
			modID := cache.modules[compName]
			if modID == "" {
				delete(cache.hierarchies, compName)
				continue
			}
			// Swapping the module swaps its panel. Sent BEFORE the hierarchy
			// so a position that gains a custom UI does not paint generated
			// rows first and replace them a moment later; a position that
			// loses one is handled client-side, which clears the panel on the
			// master_fx_info above.
			if url := ru.findModuleWebUI(modID); url != "" {
				ru.broadcastMasterFxCustomUI(ctx, compName, url)
			}
			ru.broadcastMasterFxHierarchy(ctx, compName)
			ru.broadcastMasterFxChainParams(ctx, compName)
		}
	}

	// Detect hierarchy changes.
	for _, compName := range m.loaded() {
		hierJSON, ok, _ := ru.shm.TryGetParam(0, compName+":ui_hierarchy")
		if ok && hierJSON != "" {
			if prev, exists := cache.hierarchies[compName]; !exists || prev != hierJSON {
				cache.hierarchies[compName] = hierJSON
				ru.broadcastMasterFxHierarchy(ctx, compName)
			}
		}
	}
}

// broadcastMasterFxCustomUI tells every Master FX subscriber that a position
// now has a custom panel. Separate from broadcastCustomUI, which addresses
// slot subscribers: a client can be on the Master FX tab without being
// subscribed to any chain slot.
func (ru *RemoteUI) broadcastMasterFxCustomUI(ctx context.Context, compName, url string) {
	for _, c := range ru.masterFxSubscribedClients() {
		ru.sendCustomUI(ctx, c, 0, compName, url)
	}
}

func (ru *RemoteUI) broadcastMasterFxHierarchy(ctx context.Context, compName string) {
	for _, c := range ru.masterFxSubscribedClients() {
		ru.sendHierarchy(ctx, c, 0, compName)
	}
}

func (ru *RemoteUI) broadcastMasterFxChainParams(ctx context.Context, compName string) {
	for _, c := range ru.masterFxSubscribedClients() {
		ru.sendChainParams(ctx, c, 0, compName)
	}
}

// masterFxSubscribedClients returns all clients subscribed to master FX.
func (ru *RemoteUI) masterFxSubscribedClients() []*ruClient {
	ru.mu.Lock()
	defer ru.mu.Unlock()
	var out []*ruClient
	for c := range ru.clients {
		c.mu.Lock()
		sub := c.masterFxSub
		c.mu.Unlock()
		if sub {
			out = append(out, c)
		}
	}
	return out
}

// subscribedClients returns all clients subscribed to a given slot.
func (ru *RemoteUI) subscribedClients(slot uint8) []*ruClient {
	ru.mu.Lock()
	defer ru.mu.Unlock()
	var out []*ruClient
	for c := range ru.clients {
		c.mu.Lock()
		sub := c.subs[slot]
		c.mu.Unlock()
		if sub {
			out = append(out, c)
		}
	}
	return out
}

func (ru *RemoteUI) subscribedToolClients() []*ruClient {
	ru.mu.Lock()
	defer ru.mu.Unlock()
	var out []*ruClient
	for c := range ru.clients {
		c.mu.Lock()
		sub := c.toolSub
		c.mu.Unlock()
		if sub {
			out = append(out, c)
		}
	}
	return out
}
