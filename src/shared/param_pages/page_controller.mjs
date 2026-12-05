/**
 * page_controller.mjs — the interaction model for a knob page.
 *
 * This is the part that would normally live inside shadow_ui.js as a few
 * hundred lines of view state, and therefore be untestable without a Move. It
 * is here instead, pure, with every device call injected:
 *
 *   getParam(fullKey)        -> string|null
 *   setParam(fullKey, value) -> void
 *   announce(text)           -> void          (optional)
 *   isModulated(fullKey)     -> boolean       (optional)
 *   isAutomated(fullKey)     -> boolean       (optional)
 *   now()                    -> ms            (optional, injectable clock)
 *
 * What is left for the real binding is genuinely thin: route MIDI to the
 * handlers below, call `tick()` once a frame, and call `render()`. Everything
 * with a decision in it — knob feel, staggered reads, when to rebuild, what to
 * announce — is testable here.
 *
 * Two behaviours carry most of the risk and both are pinned by tests:
 *
 *   Staggered reads. Eight live values per page is eight IPC round trips.
 *   Movy measured bulk refresh blocking ~186 ms per cycle. This reads ONE param
 *   per tick, cycling the current page.
 *
 *   Write-back suppression. A read issued before a knob turn lands after it and
 *   would drag the value backwards. Reads are ignored for a key while it is
 *   being turned and for a short settling window afterwards.
 */

import { planPages, pickMode, PAGE_KNOBS, PAGE_MENU, PAGE_PRESET, PAGE_ITEMS,
         buildTrailingPages, makeClaimer } from "./page_plan.mjs";
import { resolveChildKey, childIndexParam, childIndexToWire, childIndexFromWire,
         childName, childLabel, childPressParam } from "./child_key.mjs";
import { focusParamOf, voicesOf, voiceIndexFromLevel,
         voiceIndexFromWire, padLayoutOf, focusToken, focusPressParamOf } from "./voices.mjs";
import { buildMetaIndex, inferFromValue, isTurnable, flipsOnClick, enumIndexOf, KIND_ENUM, KIND_OPAQUE
} from "./param_meta.mjs";
import { renderPage, renderPicker, renderHint, LAYOUT_DIAL } from "./render_page.mjs";
import { renderPageMovy, drawFooter, drawHeader as drawHeaderMovy, drawBankBar,
         drawBrackets, drawPresetBody, displayValue, RULE_Y, LAYOUT_MOVY,
         movyHeaderFor, labelForCell, normalizedOf, widgetKindFor, WIDGET_BIGNUM,
         W as SCREEN_WIDTH, FOOTER_Y, FOOTER_H, BAND_H,
         MENU_LIST_X, MENU_LIST_Y, MENU_LIST_W } from "./render_page_movy.mjs";
import { resolveViz, vizDiveTarget, VIZ_SWITCH, MAX_DECLARED_EXTRA_KEYS } from "./viz.mjs";
import { widgetsGeneration } from "./widget_registry.mjs";
import { createAnimState } from "./anim_state.mjs";
import { drawMenuList } from "../menu_layout.mjs";
import { drawEnumList } from "./enum_list.mjs";
import { drawParamCard } from "./param_card.mjs";
import { createFooterPanel, beginFooterPanel, PANEL_H as FOOTER_PANEL_H } from "../footer_panel.mjs";

export { LAYOUT_MOVY };

/**
 * The knob page as FIVE ROWS instead of eight cells.
 *
 * A layout, not an engine. Everything a page is — which params are on it
 * (page_plan), what type and range they have (param_meta), how a value reads
 * (the exported displayValue), how a detent moves it (knob_engine, reached
 * through this controller's own onKnobTurn), what is spoken (announce_page) and
 * the chrome around it (render_page_movy) — is the same code under both. The
 * ONLY difference is pixel arrangement, which is the one difference the design
 * calls irreducible.
 *
 * That is the whole reason it lives here rather than in a renderer beside
 * render_page_movy.mjs. The five-row list already exists in this file and
 * already draws three page kinds through drawPageChromeList; a knobs page shown
 * as a list is that same list fed the page's PARAMS instead of its entries. A
 * mode flag threaded through render_page_movy's 1600 lines would be the `geom`
 * all-or-nothing trap in another costume.
 *
 * NOT yet selected by `param_view` — wiring that seam is a separate act with the
 * whole fleet behind it (see §4.1 of the design). Reachable today only through
 * setLayout(LAYOUT_LIST).
 */
export const LAYOUT_LIST = "list";
import { step, stepLevel, reanchor, firstGrid, jumpIndex, groupIndex } from "./page_nav.mjs";

/*
 * Menu page geometry.
 *
 * The list keeps FIVE rows, the same as every other list on this screen, in
 * both the inert and the entered state — so entering a menu highlights a row
 * rather than reflowing the page. The bracket frame is therefore drawn OUTSIDE
 * the list, not around a shrunken one:
 *
 *   row 8        top bracket arms
 *   rows 9..53   the five list rows (fills are y-1 .. y+7 from y=10,19,28,37,46)
 *   row 54       bottom bracket arms
 *
 * and horizontally the frame sits at x=2..125 while the list text starts at
 * x=10 and its right-aligned values end at x=118, so nothing collides and
 * nothing touches the screen edge.
 */
/* The rect itself now lives with the rest of the movy chrome, in
 * render_page_movy.mjs beside HEADER_H and RULE_Y — its consumers are
 * RENDERERS, and menu_layout.mjs was importing this 2300-line controller (and
 * the whole engine behind it) to obtain two integers, which is real parse cost
 * on the device's QuickJS. Re-exported under the same names so every existing
 * importer is untouched; still one definition. */
export { MENU_LIST_X, MENU_LIST_Y, MENU_LIST_W } from "./render_page_movy.mjs";
/*
 * The frame lives in the list margin, one pixel clear of the dividers.
 *
 * Horizontally: side arms at x=4 and x=123, inside the screen edge and outside
 * the text (starts x=10) and the right-aligned values (end x=118).
 *
 * Vertically there looked to be no room — five rows at a 9px stride is 45 of
 * the 47 rows between the bank bar and the footer rule. But the list only
 * FILLS a row when it is selected, and an inert menu has nothing selected, so
 * the only occupied rows are the glyphs themselves:
 *
 *   row  7          bank bar (its CURRENT-page segment is 2px, so that one
 *                   segment also occupies row 8; the rest of the bar does not)
 *   row  8          clear except under that segment
 *   row  9          top arms          <- 1px off the bar
 *   rows 10..52     glyph rows (10..16, 19..25, 28..34, 37..43, 46..52)
 *   row  53         bottom arms       <- 1px off the rule
 *   row  54         clear
 *   row  55         footer rule
 *
 * The side arms run 9..15 and 47..53, which pass through the gaps between
 * glyph rows and never touch a glyph. Nothing is given up: still five rows.
 */
const MENU_FRAME_X = 4, MENU_FRAME_Y = 9, MENU_FRAME_W = 120;
/* One clear row above the frame and one below, hence the 1 on each side. */
const MENU_FRAME_BOTTOM_INSET = 1;
/* 4, matching the divable-cell bracket in render_page_movy. It was 7, whose
 * top-left arm ran x=4..10 on row 9 -- directly over where the first list row
 * begins now that the caret is gone, so the two merged into one blob in the
 * corner. Shorter arms clear the text AND read the same: a bracket is a corner
 * tick, not a border. */
const MENU_BRACKET_LEN = 4;

/*
 * The scroll-arrow column for a page-chrome list.
 *
 * drawMenuList's default is 120, which is right for a list that owns the whole
 * 128px screen: the arrow occupies 120..124 and nothing else is out there. This
 * list does not own the screen — MENU_FRAME's right arm is the column x=123,
 * rows 47..53, and an INERT menu longer than five entries draws both (the
 * brackets and a down arrow at 120..124, rows 52..54). They would land on top of
 * each other in the bottom-right corner and read as a smudge, not as two marks.
 *
 * The frame's exclusion zone on the right is x >= 117 on rows 9 and 53 (the
 * corner arms) plus the whole column x=123. 114 is NOT far enough — rendered
 * and looked at: the down arrow's foot lands on row 53 at x=115 and x=117, one
 * pixel off the arm and then on it, and the two read as a single blob in the
 * corner. 110 clears the arm by three columns and the arrow reads as an arrow.
 *
 * drawMenuList derives the right-hand value edge from this, so values pull in to
 * 108 while an arrow is on screen and go back out to 118 when it is not.
 */
const MENU_LIST_INDICATOR_X = 122;

/*
 * THE ONE LIST, as a page-chrome list.
 *
 * Every row on a menu page, an items page and the section picker is drawn here,
 * by the same drawMenuList that draws the slot editor, Master FX, the file
 * browser and the enum picker. Before this it was renderPicker, which was
 * *similar* — same rect, same five rows, same 9px stride — and similar is what
 * this project exists to end.
 *
 * WHAT MOVED, so nobody has to rediscover it from a photograph:
 *
 * 1. THE SCROLL WINDOW. renderPicker centred the cursor:
 *        first = clamp(cur - floor(rows/2), 0, total - rows)
 *    drawMenuList reserves the last row instead (`keepOffLastRow`):
 *        first = max(0, sel - (rows - 2))
 *    For a 10-entry list in a 5-row window:
 *        sel=0  picker 0..4  (sel on row 0)   list 0..4  (sel row 0)   same
 *        sel=3  picker 1..5  (sel on row 2)   list 0..4  (sel row 3)
 *        sel=5  picker 3..7  (sel on row 2)   list 2..6  (sel row 3)
 *        sel=9  picker 5..9  (sel on row 4)   list 6..9  (sel row 3)
 *    So: the cursor now settles on the FOURTH row rather than the middle one,
 *    and at the very end of a list the window shows four entries with the fifth
 *    row blank rather than five with the cursor on the bottom row. That is
 *    accepted, not incidental — it is how every other list in the shadow UI
 *    already scrolls, and one list means one scroll rule.
 *
 * 2. Rows gain a "> " cursor prefix, the selected row's fill spans the whole
 *    128px width rather than stopping at the rect, and scroll arrows appear
 *    (renderPicker drew none at all, so a long list gave no sign it continued).
 *
 * 3. Labels truncate a little sooner: drawMenuList budgets a fixed 6px per glyph
 *    and pays 2 glyphs for the cursor prefix, where renderPicker measured the
 *    proportional font with fitText. ~14 chars against ~21 on a valueless row.
 *
 * `announce: false` is not optional. This controller already announces every
 * menu / items / section move itself (announceEntry, announcePageChange, the
 * picker's own announce) with position and value; letting drawMenuList announce
 * as well would say everything twice to a screen-reader user.
 *
 * EXPORTED, and chain_editor_chrome.mjs's module picker draws through it too.
 * That file already imports MENU_LIST_X/Y/W from here, with the note "imported
 * rather than restated: the two pickers must occupy the SAME rectangle, and a
 * second copy of 'x 8, y 10, w 112' is how they would come to stop doing so".
 * The row renderer is the same argument one level up: converting the page
 * chrome and leaving the module picker on renderPicker would put two different
 * lists in one rectangle, which is the drift this whole exercise exists to end.
 * The picker draws no bracket frame, so the arrow column is more conservative
 * there than it needs to be — identical is worth more than six pixels.
 */
/*
 * `editMode` is drawMenuList's OWN affordance — the selected row's value prints
 * as `[value]` — not a new one. §3.2 of the design named it the survivor of the
 * four spellings (`< value >`, `[value]`, a bracketed LABEL, and nothing at all)
 * that the six hand-rolled row loops had drifted into, so the knob page drawn as
 * a list inherits it rather than inventing a fifth.
 */
export function drawPageChromeList(ctx, rect, entries, index,
                                   { editMode = false, area = null } = {}) {
    /* The surface the rows may paint across -- the highlight, the value edge
     * and the scrollbar. The screen unless a caller embedding the page hands
     * its own; the indicator keeps its distance from that surface's edge. */
    const areaX = area && Number.isFinite(area.x) ? area.x : 0;
    const areaRight = area && area.w > 0 ? areaX + area.w : SCREEN_WIDTH;
    drawMenuList({
        ctx,
        items: entries || [],
        editMode: !!editMode,
        selectedIndex: (index | 0) < 0 ? -1 : (index | 0),
        listArea: { topY: rect.y, bottomY: rect.y + rect.h,
                    leftX: areaX, rightX: areaRight },
        labelX: rect.x,
        indicatorX: areaRight - (SCREEN_WIDTH - MENU_LIST_INDICATOR_X),
        indicatorBottomY: rect.y + rect.h,
        getLabel: (e) => (e && e.name != null ? String(e.name) : ""),
        /* A menu entry carries a value; a section carries a page count, and a
         * one-page section says nothing rather than "1". */
        getValue: (e) => {
            if (!e) return "";
            if (e.value !== undefined && e.value !== null && e.value !== "") return String(e.value);
            return e.pages > 1 ? String(e.pages) : "";
        },
        valueAlignRight: true,
        /* The label floor below makes long values truncate, which on a knobs
         * page is most of them: "1/2 bar" becomes "1/2...", "kick_01.wav"
         * becomes "kick...". That is the right trade for the UNSELECTED rows —
         * a readable label beats a readable value when you are choosing which
         * row to act on — but it would leave the row you are actually ON
         * unreadable too, and there is no other way to see the full value from
         * here. So the selected row's value marquees, exactly as its label
         * already does. Costs nothing when the value fits. */
        scrollSelectedValue: true,
        /* `valueX` is the LEFT FLOOR a right-aligned value may not cross, and
         * its default (92) is calibrated for a value edge at 126. Here the edge
         * is 118, or 108 with an arrow on screen, and the floor then wins: "Off"
         * right-aligned to 108 wants x=90, gets pushed to 92, and is truncated
         * to fit the 16px left over — it rendered as "Of". renderPicker had no
         * floor at all (it right-aligned and fitted the LABEL to what was left),
         * so the floor goes to the list's own left edge and the label budget,
         * which drawMenuList already derives from the value's position, does the
         * work. Found by rendering it and looking, not by reading it.
         *
         * Handing the floor over like this is also why this is the ONE list that
         * needed drawMenuList's `minLabelChars` — with no value-column floor of
         * its own, a wide value took the whole row and left `A...` / `B...` for
         * two different samples. The general floor is drawMenuList's default, so
         * nothing is passed here; see THE LABEL FLOOR in menu_layout.mjs and
         * tests/host/test_list_label_floor.sh. */
        valueX: rect.x,
        /* Values end at x=118, not the 126 a full-width list uses: the frame's
         * right arm is the column x=123 and it runs through the first and last
         * glyph rows. This is the number renderPicker used (r.x + r.w - 2) and
         * the number the MENU_FRAME comment above is written against. */
        valuePaddingRight: 10,
        announce: false,
    });
}
import { knobInit, knobStep } from "../knob_engine.mjs";
import { formatParamForSet, learnEnumWireFormat, enumWireValue } from "../param_format.mjs";
import { announcePage, announceTouch, announceTurn, announcePageContents } from "./announce_page.mjs";

/** Ticks a key ignores incoming reads after being turned (~200 ms at 44 Hz). */
export const SETTLE_TICKS = 9;

/**
 * Ticks the neighbour-prefetch lane stays shut after a page change.
 *
 * A full page of 8 knobs is 9 rotation stops, so 12 covers one whole pass with
 * room for the viz extra key and the lane's own stop: the page you ARRIVED on
 * refreshes completely before anything reads for a page nobody is looking at.
 */
export const PREFETCH_HOLD_TICKS = 12;

/**
 * Minimum gap between announcements for the SAME key while it is being
 * turned continuously. A fast physical spin decodes to one MIDI CC message
 * per detent — measured on device at up to ~286/s during a fast Braids turn
 * — and every one of those was reaching `announce()`, which always writes to
 * shared memory and bumps a sequence number for the screen-reader consumer
 * to pick up (`host_send_screenreader`, `src/shadow/shadow_ui.c`) whether or
 * not TTS is actually speaking. No one can follow 286 announcements a
 * second, sighted or not, and competing with that many per-detent writes for
 * the same tick budget as rendering was the real cause behind the frame rate
 * dropping under a fast turn (17fps idle -> 5fps while flooded) — this
 * throttle is a genuine UX fix on its own merits, and it happens to be the
 * perf fix too. */
export const ANNOUNCE_THROTTLE_MS = 120;

/**
 * Minimum gap between setParam WRITES for the same key while it is being
 * turned continuously.
 *
 * Measured on device: a fast physical spin decodes to 250-320 MIDI CC
 * messages/second (one per detent), and — confirmed by bypassing it —
 * `setParam` per detent is what was dropping the grid's own redraw rate from
 * ~17fps to 5fps under that load, not rendering (every draw primitive
 * measures near-zero) and not `announce()` (throttling that alone changed
 * nothing). 50 writes/sec is already finer than a human ear or a knob's own
 * declared `step` resolution needs during a fast sweep — the value the
 * screen shows and the value used for the next detent's math (`s.values`,
 * `knobStates`) update on EVERY detent regardless; only the outbound
 * `setParam` IPC call is paced. A write that misses this window is not
 * dropped — see `pendingWrite` below — it is caught by the next tick or by
 * release, so the final settled value always reaches the device exactly. */
export const SETPARAM_THROTTLE_MS = 20;
/*
 * How long a `commit: "release"` key waits for a hand that never lets go.
 *
 * Such a key is written when the knob is RELEASED, not per detent — see
 * onKnobTurn. The release is the real boundary; this is only the backstop for
 * a turn the cap sensor never saw, which would otherwise leave the choice on
 * screen and never on the device.
 */
export const RELEASE_COMMIT_IDLE_MS = 1000;

/**
 * How many modulated params get a live re-read per tick.
 *
 * The staggered cursor exists because eight values is eight IPC round trips,
 * and it works because a human turns one knob at a time. A modulation source
 * breaks that: those values move on their own, continuously, and on the shared
 * cursor each one refreshes only every `stops` ticks — about 5Hz, which
 * against a 1/8-note LFO is undersampled enough that the dot wanders instead
 * of sweeping.
 *
 * Modulated keys therefore get their own lane, ONE per tick, rotating.
 *
 * One, not three. Three was the first guess and it cost more than it bought:
 * at ~2.8ms a read that is 8.4ms of blocking on top of the cursor read, every
 * tick, and measured on device it dragged the whole UI from 42 ticks/sec down
 * to ~28 — visible as dropped frames everywhere, to make a dot smoother that
 * was already smooth. The common case is a single modulated param on the
 * page, and that gets the full tick rate either way; three modulated params
 * now refresh at ~14Hz each instead of 42Hz, which still reads as motion.
 *
 * Cheaper per tick than the old per-draw `:modulated` polling it replaced, so
 * the fast lane is not a net cost.
 *
 * The real fix for the many-modulated case is publishing effective values in
 * shared memory the way slot mute/solo now is — the shim already computes
 * them every block, and it would cost nothing per frame instead of 2.8ms.
 */
export const MOD_FAST_READS_PER_TICK = 1;
/* One rotation stop in this many goes to the modulation probe, for a consumer
 * that injects no `isModulated`. Not a read budget -- it SPENDS a stop, so the
 * budget stays exactly one read per tick; see the probe for why that matters. */
export const MOD_PROBE_EVERY = 6;

/**
 * How long the header keeps following a knob that was TURNED but is not held.
 *
 * A claim made by touch is given up by the note-off. A claim made by a turn
 * alone has no such event — nothing is under a finger — so it has to time out
 * or the cell it claimed stays inverted for the rest of the session. That was
 * the "Shape cell stays highlighted after its value changes" report: an enum
 * you nudge, on a knob whose capacitive pad did not register the nudge.
 *
 * Long enough to read the name and value you just changed, short enough that
 * it reads as a readout rather than as a stuck cell.
 */
export const TURN_CLAIM_MS = 1200;

/*
 * How long the enum option list stays up after the last detent.
 *
 * A knob steps an enum one option at a time, which is fine for Off/On and
 * useless for a 47-model macro oscillator: you cannot see what is coming. The
 * picker (hold, then click) is one answer; the PEEK is the other, and it costs
 * no gesture at all — the turn raises it.
 *
 * A deadline is the only way out, because a turn has no release event coming:
 * a knob can be moved without the capacitive touch ever registering, which is
 * the same reason TURN_CLAIM_MS exists just above.
 *
 * It must OUTLIVE TURN_CLAIM_MS (1200). The two are raised by the same detent
 * and describe the same parameter -- the header names it, the list shows what
 * is either side of it -- so a shorter peek takes the option list down while
 * the header is still claiming the cell, and the screen answers half a
 * question. Reported from the device as simply "the peek disappears too
 * quickly".
 *
 * It USED to be 700, chosen to match the chain editor card's
 * KNOB_CARD_DECAY_MS. That was a coincidence of two numbers rather than a
 * shared rule -- the card lives in the chain editor and this list on the knob
 * grid, so they never coexist -- and matching it bought nothing while costing
 * the read. Still deliberately NOT the same variable, for that reason.
 */
export const ENUM_PEEK_MS = 1500;

/** How many times a page will re-read the contract waiting for late metadata. */
export const META_RETRY_LIMIT = 8;
/** Ticks between those attempts (~1 s at the shadow UI's 344 Hz tick).
 *  Paced by wall-clock rather than by page sweeps: an 8-key page wraps every
 *  9 ticks, which would burn the whole retry budget in under two seconds —
 *  long before a module that loads a ROM has finished. */
export const META_RETRY_INTERVAL_TICKS = 344;

/**
 * Ticks between a SELECTION and the contract re-read it earns (~500 ms).
 *
 * A selection can republish the whole parameter set — that is what choosing a
 * preset, a soundfont or a CLAP effect IS — but it does not republish it
 * SYNCHRONOUSLY. schwung-airwindows updates its selected index inside
 * set_param, so `plugin_name` is instantly right, and then schedules the
 * actual plugin load on a worker thread 300 ms later
 * (clap_fx.cpp:806-822, PLUGIN_LOAD_DEBOUNCE_MS). `chain_params` is generated
 * from the LOADED plugin, so for that whole window it still describes the
 * previous effect. Reading the instant the write lands therefore caches the
 * wrong contract: reported from hardware as the grid sitting exactly one
 * selection behind.
 *
 * So the read waits, and the deadline is RE-ARMED on every detent: a spin down
 * a 519-effect list costs one read at the end, not 519 on the way.
 *
 * In MILLISECONDS, not ticks. The thing being waited out is another process
 * debounce, which is in milliseconds, and the shadow UI tick rate is neither
 * fixed nor owned by this file.
 *
 * A deadline is a guess about someone else's debounce, which is why it is
 * backed by the bounded re-arm below rather than trusted on its own. Where a
 * module implements `is_loading` the host uses its ready edge instead
 * (shadow_ui_param_pages.mjs) — that is a genuine signal and a better one.
 * This exists because most of the fleet does not implement it, and correctness
 * cannot be a thing third-party modules have to remember to opt into.
 */
export const CONTRACT_SETTLE_MS = 500;
/**
 * How many times that deadline re-arms while the answer still looks unsettled.
 *
 * Bounded, and small: three reads is ~8 ms of IPC spread over a second and a
 * half. Unbounded would mean a module whose contract legitimately never
 * changes polls forever.
 */
export const CONTRACT_SETTLE_RETRIES = 3;

/**
 * How many times a page will re-try a contract read that FAILED.
 *
 * Bounded for the same reason META_RETRY_LIMIT is: a component whose channel
 * never answers must cost a fixed number of reads, not one per interval for
 * the rest of the session.
 */
export const CONTRACT_RETRY_LIMIT = 40;
/**
 * Ticks between those attempts. Much tighter than META_RETRY_INTERVAL_TICKS —
 * a failed claim is transient (the param channel unblocks as soon as whatever
 * was hogging it returns), and until it clears the grid is showing the
 * PREVIOUS page set, or none at all on a first load. One read per interval
 * while unresolved and zero once resolved, so the read budget is unaffected in
 * the normal case.
 */
export const CONTRACT_RETRY_INTERVAL_TICKS = 30;
/**
 * After the retry budget is spent, how often to quietly probe again.
 *
 * Giving up releases the screen — holding it forever on a component that will
 * never answer is worse than drawing the no-page fallback — but before this
 * existed, giving up ALSO meant never asking again, so the component stayed
 * blank for the rest of the session and only a navigate-away-and-back fixed
 * it. Reported from the device: loading tablor drew a blank chain, and
 * "switching to another chain and back I saw it".
 *
 * The cause there was a module copying 116 files (20.4 MB) inside
 * create_instance, on the SPI callback — so the contract genuinely could not
 * be read for several seconds, and no retry budget is the right answer to
 * that. What IS ours is that the recovery has to be automatic.
 *
 * Ten seconds: slow enough to be free (one read per interval, and only while
 * the component is unreadable), fast enough that a user who steps away and
 * looks back finds it working.
 */
export const CONTRACT_RECOVER_INTERVAL_TICKS = 600;

/* How long a trigger press stays interesting to the renderer (its burst is
 * still on screen), and how many overlapping presses to keep. Both exist only
 * to bound the list — the renderer decides what it actually draws. */
const TRIGGER_BURST_KEEP_MS = 400;
const TRIGGER_BURST_MAX = 4;
/*
 * ONE FIRE PER GESTURE, on the knob path only.
 *
 * A jog click is one gesture per press, so it may repeat as fast as a finger
 * can manage and nothing limits it. An encoder is not: one flick of the wrist
 * is a dozen detents, and a trigger is by definition something that DOES a
 * thing — magneto's `["Play","Save"]` would write a file per detent.
 *
 * THIS WAS A RATE LIMIT FIRST, AND A RATE LIMIT IS THE WRONG SHAPE. "At most
 * once per 250ms" still fires eight times across a two-second spin, which is
 * what came back from the device: "gesture test fires repeatedly on detent."
 * The docs already promised the right behaviour — "a whole flick of the
 * encoder counts as one press" — so the implementation was the thing that
 * disagreed, not the intent.
 *
 * So it LATCHES: the first detent fires, every detent after it extends the
 * gesture, and the latch clears only once the knob has been still for
 * TRIGGER_KNOB_GESTURE_GAP_MS. A spin of any length is one fire; letting go
 * and flicking again is two.
 *
 * 270ms is chosen against the two things it must separate. Detents inside a
 * deliberate turn arrive tens of milliseconds apart, so any plausible spin
 * stays latched; and 270ms of stillness is longer than a hand pauses
 * mid-gesture but shorter than the beat between two intended presses.
 *
 * It was 400 and that felt sluggish on hardware -- "the cooldown needs to be a
 * bit shorter, try 2/3 the length". The floor is set by the SLOWEST deliberate
 * turn that should still count as one gesture, not by the fastest, so there is
 * room to come down further if a slow sweep still re-fires. Note the RELEASE
 * re-arm below carries most of the real load: the gap only governs a gesture
 * the cap sensor never saw.
 */
const TRIGGER_KNOB_GESTURE_GAP_MS = 270;

/*
 * A page whose eight encoders address parameters.
 *
 * Normally that is exactly PAGE_KNOBS. A CUSTOM UI PAGE may also be a browser
 * -- a module drawing its own preset picker, where jog steps presets and the
 * knobs still edit the sound -- and that page has to be PAGE_PRESET for the
 * jog, the enter/exit gesture and the announcements to work. It carries `keys`
 * as well, and this is what lets those keys be turned.
 *
 * Deliberately narrow: it asks whether the page HAS keys, not what kind it is,
 * so a preset or items page that carries none behaves exactly as before. That
 * is the property that made this safe to relax at all -- twenty-two places
 * branch on PAGE_KNOBS and only the three that mean "can this be turned or
 * read" use this.
 */
function pageHasKnobs(p) {
    return !!(p && Array.isArray(p.keys) && p.keys.length &&
              (p.kind === PAGE_KNOBS || p.canvas));
}

/* A canvas page that declared extra_keys: read-only values it draws from. */
function canvasHasExtraKeys(p) {
    return !!(p && p.canvas && Array.isArray(p.canvas.extraKeys) &&
              p.canvas.extraKeys.length && Array.isArray(p.keys));
}

export function createController(io = {}) {
    const getParam = io.getParam || (() => null);
    const rawSetParam = io.setParam || (() => {});
    /* Called AFTER a value is committed, with what was actually written.
     *
     * The p-lock gesture needs exactly this moment: "hold a step, turn a knob"
     * has to record the value the knob produced, and only the commit knows it
     * (the turn walks from a cached value through the parameter's own step and
     * range). The host owns everything else -- which step is held, whether the
     * page belongs to a chain slot -- so this stays one optional call rather
     * than the controller learning about step buttons. */
    const onValueWritten = io.onValueWritten || null;
    /* WRAPPED, not hooked at one call site. A knob turn's write is DEBOUNCED --
     * the turn sets a pending value and `flushDueWrites` writes it a moment
     * later -- so hooking the immediate commit missed the very gesture this
     * exists for: verified on the device, where the parameter moved and the
     * hook never fired. There are six write sites and they will not stay six;
     * wrapping is the only version that cannot drift. */
    const setParam = (key, value) => {
        const r = rawSetParam(key, value);
        if (onValueWritten) onValueWritten(key, value);
        return r;
    };
    const announce = io.announce || (() => {});
    /*
     * Optional: is this param currently driven by a modulation source?
     *
     * THE DEFAULT IS THE DEVICE'S OWN ANSWER, not "no", and that correction is
     * the third instance of one blind spot. A module that binds this
     * controller from its own `ui_chain.js` (9W9) supplies an io of
     * getParam/setParam/announce and nothing else, so it took the old
     * `() => false`: `modCache` was empty for every key, `refreshModulatedValues`
     * had nothing to read, and the pointer showed the BASE while an LFO or an
     * automation lane drove the parameter underneath it. Nothing was wrong on
     * screen -- the knob simply never moved, which reads as "automation isn't
     * playing" rather than as a missing hook. The same layer split hid the
     * enum peek and the p-lock gesture from the same modules.
     *
     * `<key>:modulated` is served by the chain for every chain target, so the
     * consumer that HAS a chain behind it gets the marks by existing, and one
     * that does not answers "" and lands on false exactly as before. The host
     * still injects its own (`isHierarchyParamModulated`), which adds a
     * base-vs-live fallback for targets that do not implement `:modulated`;
     * this default deliberately does not, because a guess belongs with the
     * consumer that knows what its keys are.
     *
     * It costs ONE read per tick, on the value rotation that was already
     * paying for that key -- never per draw. That distinction is what the
     * comment at `modCache` is about.
     */
    const isModulated = io.isModulated || null;
    /*
     * Optional: is this param driven by a SEQUENCER'S AUTOMATION LANE?
     *
     * A lane moves a parameter the way an LFO does, so it gets the same
     * motion -- pointer on `:base`, the dot riding `:effective` -- and a host
     * used to buy that by answering yes to `isModulated`. That cost the
     * grammar: the cell then wore the modulation tilde, so a lane and an LFO
     * drew the same mark and a parameter under both said it once.
     *
     * Asking separately keeps the motion and gives the lane its own mark (a
     * 2x2 beside the label, `drawAutomatedMark`). Absent, nothing changes: no
     * key is automated and every mark draws as before. No default probe --
     * unlike modulation there is no chain key that answers this; the lane is
     * the host's. Asked on the same rotation stop as `isModulated`, never per
     * draw.
     */
    const isAutomated = io.isAutomated || null;
    /*
     * WHICH STEP BUTTON IS HELD, 0..15, or -1.
     *
     * Asked of the device by default, because the alternative is another
     * facility that only the host's io has -- the mistake that left 9W9 with
     * no enum peek, no p-lock and no modulation marks. The shim publishes it
     * as a byte in SHM (it decides the same question for the write side, so
     * the value shown and the value a turn replaces cannot disagree), and
     * reading a byte costs nothing, unlike a param round trip at ~2.8 ms.
     *
     * Injectable so tests can drive it, and `typeof`-guarded so the preview
     * harness -- node, no device, no bindings -- simply sees no step held.
     */
    /* The device's answer, right now, guarded -- as opposed to `s.heldStep`,
     * which the rotation only refreshes on a KNOB page. Clearing a step's
     * automation is not a knob-page fact: on a module's own grid the screen is
     * often its section picker or a menu when the finger goes down, and the
     * gesture must still work there. Measured: the whole-step clear did
     * nothing on 9W9 for exactly this reason, while the same press worked on
     * the host's grid. */
    const liveHeldStep = () => {
        try {
            const v = heldStepOf();
            return (typeof v === "number" && v >= 0) ? v : -1;
        } catch (e) { return -1; }
    };
    /* The shim's p-lock counter, bumped ONLY when a lock is confirmed to have
     * landed. Optional: a module binding this controller from its own
     * ui_chain.js supplies getParam/setParam/announce and nothing else, and
     * falls back to the deferred read below. */
    const plockSeqOf = typeof io.plockSeq === "function" ? io.plockSeq : null;
    const heldStepOf = io.heldStep || (() => {
        try {
            return (typeof globalThis.shadow_get_held_step === "function")
                ? globalThis.shadow_get_held_step() : -1;
        } catch (e) { return -1; }
    });
    /*
     * MOVE'S DELETE BUTTON, and whether the held press has become a HOLD.
     *
     * ASKED OF THE DEVICE BY DEFAULT, for the reason stated twice above and
     * learned a third time here: a module that binds this controller from its
     * own ui_chain.js -- 9W9 -- supplies getParam/setParam/announce and
     * NOTHING ELSE. I put both of these on the host's component io, so on 9W9
     * `io.deleteHeld` was undefined and the gesture could not fire. Traced on
     * hardware: `[dk] touch slot=1 haveIo=undefined`.
     *
     * That is the same layer split that once left 9W9 with no enum peek, no
     * p-lock and no modulation marks, and the comment on `isModulated` says so
     * in as many words. I read it earlier today and still reached for the io.
     *
     * Both are SHM bytes, so the default costs nothing -- unlike a param round
     * trip at ~2.8 ms -- and `typeof`-guarded so the preview harness (node, no
     * device, no bindings) simply sees them false.
     */
    const deleteHeldOf = io.deleteHeld || (() => {
        try {
            return (typeof globalThis.shadow_get_delete_held === "function")
                ? globalThis.shadow_get_delete_held() === 1 : false;
        } catch (e) { return false; }
    });
    /*
     * A SCENE SNAPSHOT IS ARMED FOR EDITING. Delete + knob then means "take
     * this knob OUT OF THE SNAPSHOT" (the shim turns the armed write into an
     * unlock, SCENE_EDIT_UNLOCK) -- and the lane clear below fires on the
     * TOUCH that precedes that turn, so without this the one gesture did
     * both: the knob left the scene AND its clip automation was erased. The
     * armed edit is the more specific context, so it owns Delete; disarm to
     * clear automation. Same SHM-default shape as the two above.
     */
    const sceneArmedOf = io.sceneArmed || (() => {
        try {
            if (typeof globalThis.shadow_get_scene_state !== "function") return false;
            const st = globalThis.shadow_get_scene_state();
            return !!st && Number.isInteger(st.edit) && st.edit >= 0;
        } catch (e) { return false; }
    });
    const heldStepIsHoldOf = io.heldStepIsHold || (() => {
        try {
            return (typeof globalThis.shadow_get_held_step_is_hold === "function")
                ? globalThis.shadow_get_held_step_is_hold() === 1 : true;
        } catch (e) { return true; }
    });
    /*
     * Optional: how the HOST wants a value read on a given surface.
     *
     *   formatValue(fullKey, raw, surface) -> string | null
     *   surface: "cell" (a 30px label band) | "header" (the held-knob strip,
     *            also what the screen reader speaks)
     *
     * For values whose reading cannot be declared statically, the way an enum's
     * can with options/short_options. An LFO's target is stored as "fx1" and
     * reads "FX 1: Room Size" — only the host knows what is loaded in fx1, and
     * resolving it costs IPC, so both the lookup and its caching stay on the
     * host side of the injection. Returning null falls back to the ordinary
     * displayValue path, so a formatter can answer for one key and ignore the
     * rest.
     *
     * Given the FULL key, like getParam and setParam — the renderer works in
     * bare page keys and an io that had to handle both spellings would be an
     * invitation to handle one of them wrong.
     */
    const formatValue = io.formatValue || null;
    /*
     * Optional: may this key raise the enum peek on a turn?
     *
     *   allowEnumPeek(fullKey, meta) -> true | false | null
     *
     * The controller already declines on a list layout -- a row prints the
     * option in full, so the panel covers a legible answer with the same one --
     * and a grid cell can be in that same position when its box fits the whole
     * option. Whether it does is a question about the HOST's cells, not about
     * this metadata, so it is injected on the same terms as formatValue:
     * absent, or null for a given key, and the existing rule decides.
     *
     * It can only DECLINE. `true` does not force a peek past the list, wide-
     * graphic or switch gates, because those are facts about what is already
     * on screen. Named apart from enumPeek(), which is the getter a frame owner
     * draws from.
     */
    const allowEnumPeek = io.allowEnumPeek || null;
    /*
     * Optional: load a module-supplied card drawer.
     *
     *   loadCard(scriptPath, overlayRef) -> function | null
     *
     * Same shape and same reason as isModulated and formatValue above — the
     * library cannot read a file and must not try, so the host injects the
     * loader and a caller that has none simply gets no cards. That is the whole
     * default-off story: a module may declare card_script for years and nothing
     * changes until a host offers to load it.
     *
     * ⚠ THE LOAD IS NOT ON THE DRAW PATH. It is called from onKnobTouch, on the
     * first touch of a declaring parameter, and the answer is cached for the
     * session — including a null, which is never retried. Nothing module-side
     * is resident while the grid is up and the host loader has no cache of its
     * own, so a load from the draw would evaluate a script every frame.
     */
    const loadCard = io.loadCard || null;
    const now = io.now || (() => Date.now());
    /* Graphics default on; a caller can pass `enableViz: false` to keep the
     * plain grid (a tool that wants every cell individually addressable), and
     * `vizOverrides` to correct a wrong detector guess without a module
     * release — see viz.mjs resolveViz. */
    const vizEnabled = io.enableViz !== false;
    const vizOverrides = io.vizOverrides || null;
    /*
     * The trailing pages, re-evaluated on every plan.
     *
     * A function rather than an array because the rows are conditional — Save
     * and Delete mean nothing with no preset loaded — and the page set outlives
     * those conditions. Same shape as SLOT_GRID_ACTIONS' conditional-row
     * filter, just evaluated by the host instead of filtered here: the
     * controller does not know what a preset is.
     */
    let trailingMenusCache = null;
    const trailingMenus = () => (trailingMenusCache =
        (typeof io.trailingMenus === "function" ? (io.trailingMenus() || []) : []));
    /*
     * ...EXCEPT ON A VISIBILITY RE-PLAN, which reuses the last answer.
     *
     * The host's answer is not free: shadow_ui's componentTrailingMenus does a
     * BLOCKING `<prefix>:state` read to mark the preset row modified -- 6-7 ms
     * on lost-and-found. A gating enum re-plans on every value it writes, so a
     * turn paid that on most ticks: measured on the device, the JS tick went
     * from 13.5 ms to 22.7 ms and the grid from 56 fps to 25-33 for the length
     * of the turn, on exactly the knobs whose page also re-lays-out -- reported
     * as an enum that "skips, flickers and snaps back". Nothing a visible_if
     * flip changes lives in these rows (they belong to the component, not to a
     * param), so the rows load() or refreshTrailing() last fetched still hold.
     * Every OTHER plan keeps asking. test_visible_if_replan_no_host_reads.sh.
     */
    const lastTrailingMenus = () =>
        (trailingMenusCache !== null ? trailingMenusCache : trailingMenus());

    const s = {
        /* Per-controller, and it outlives a page change on purpose — see the
         * `anim` field at the renderPageMovy call. */
        anim: createAnimState(),
        slot: 0,
        component: "synth",
        prefix: "synth",
        pages: [],
        pageIndex: 0,
        fingerprint: null,
        metaIndex: null,
        layout: LAYOUT_DIAL,
        revealValues: false,
        touched: -1,
        values: Object.create(null),
        decorations: null,
        /* staggered read cursor */
        cursor: 0,
        /* key -> last-read modulation flag, refreshed on the read cursor
         * rather than per cell per draw. See tick(). */
        modCache: Object.create(null),
        /* key -> last-read automation flag, same cadence as modCache. Kept
         * apart because the two draw different marks; `moving()` is where
         * they are one question again. */
        autoCache: Object.create(null),
        /* Selected child per child-level, by level key. See childResolve(). */
        childIndex: Object.create(null),
        /*
         * The voice index syncVoiceFromModule last ACTED on, and the memoised
         * voice list. The latch is what makes the follow an EDGE: all three
         * focus inputs report a steady state, so without it a constant answer
         * re-navigates on every rotation stop and the user cannot leave the
         * page. Null means "nothing adopted yet", so the first answer after a
         * component load still lands on the focused voice.
         */
        voiceLatch: null,
        voiceCacheFor: undefined,
        voiceCache: null,
        /* A page name to land on once the pages exist; see restorePage(). */
        restoreName: null,
        /* key -> live modulated ("effective") value, for the dot on the arc.
         * Only modulated keys are in here, and they get their own fast lane in
         * tick() because they are the only values that move on their own. */
        modValues: Object.create(null),
        modProbeCursor: 0,
        /* The step-held read: which step, what each key is locked to there,
         * and how far round the page the reads have got. */
        heldStep: -1,
        heldValues: Object.create(null),
        heldCursor: 0,
        heldDecOwned: false,
        /* One refusal read per held-step gesture, not per detent. */
        stepRefusalChecked: false,
        pendingRefusal: null,
        /* Which step a pending write was made under, by key -- see sendPending. */
        pendingStep: Object.create(null),
        /* The lock map: two 16-bit masks, fetched once per held-step gesture. */
        lockMap: null,
        lockMapFor: -1,
        lockMapPanel: createFooterPanel(),
        /* Delete held while a step is: armed, and whether a knob was picked. */
        stepClear: null,
        /* Rotates over the modulated keys, so the fast lane stays bounded. */
        modCursor: 0,
        /* key -> tick at which reads may resume */
        settleUntil: Object.create(null),
        /* key -> ms of the last detent, for `commit: "release"` keys only. */
        releaseTurnMs: Object.create(null),
        tickCount: 0,
        /* Tick at which the neighbour-prefetch lane may resume; armed on every
         * page change so the arrived page gets one whole pass to itself. See
         * neighbourPrefetch(). */
        prefetchHoldUntil: 0,
        knobStates: Object.create(null),
        /* key -> ms of the last announce() for that key — see ANNOUNCE_THROTTLE_MS */
        lastAnnounceMs: Object.create(null),
        /* key -> ms of the last setParam() WRITE for that key, and key -> the
         * latest computed wire value still waiting to be written because it
         * arrived inside the throttle window — see SETPARAM_THROTTLE_MS. */
        lastWriteMs: Object.create(null),
        pendingWrite: Object.create(null),
        /* the caller acts on these; the controller never opens a screen itself */
        pending: null,
        /* Page picker: the answer to 76 pages. Open, jog to scroll, click to
         * jump. Held here rather than in the host because it is navigation over
         * the page set, which is what this module is for. */
        pickerOpen: false,
        pickerIndex: 0,
        pickerEntries: [],
        /* First-run gesture hint. Shown until the user does literally anything,
         * then gone for the session — a timer would either be too short to read
         * or long enough to be in the way. */
        hintLines: null,
        hintShown: false,
        /* Out-of-band status the UI wants but no module declares in
         * chain_params. Folded into the read cursor rather than polled
         * separately, so it costs one slot in the rotation, not a frame. */
        presetName: null,
        /* Metadata that arrives after the module reports ready. osirus loads a
         * ROM asynchronously and publishes `rom_index` as ["(loading)"]; baked
         * once at load time, that enum would read "(loading)" for the rest of
         * the session. Re-resolution is bounded and latching — see maybeResettle. */
        metaRetries: 0,
        metaSettled: false,
        /* The `<prefix>:ui_hierarchy` read FAILED — the channel would not
         * answer — so we do not know what this component declares and nothing
         * has been planned from it. See load() and maybeReresolveContract. */
        contractUnresolved: false,
        /* Retries exhausted: the screen is released but a slow probe keeps
         * looking, so an unreadable component recovers without the user
         * having to navigate away and back. */
        contractGaveUp: false,
        /* key -> ms when a trigger last fired, for the bang flash. */
        triggerFiredAt: Object.create(null),
        /* key -> ms of the last KNOB-driven fire, for the knob cooldown only.
         * Deliberately separate from triggerFiredAt: that one is a LIST the
         * renderer trims, and a click must never be rate-limited by it. */
        triggerKnobLastMs: Object.create(null),
        contractRetries: 0,
        /* Wall-clock ms at which a selection-driven contract re-read comes
         * due, or 0 for none pending. Re-armed per detent — see
         * CONTRACT_SETTLE_MS. */
        contractDirtyAt: 0,
        contractSettleTries: 0,
        /* Fingerprint of the previous POST-DEADLINE reading. Two that agree is
         * what "settled" means here; see maybeSettleContract. */
        contractSettleLastFp: null,
        /* null = never asked, true/false = latched. See isLoadingSays. */
        isLoadingSupported: null,
        /* Param keys a visible_if condition reads. A condition is driven by a
         * VALUE, which moves without the declared contract moving, so the
         * fingerprint cannot see it — these are watched explicitly instead.
         * Cheaper and more exact than polling: only these keys can change what
         * is visible, and we already read every key on the page. */
        conditionKeys: new Set(),
        /* What each condition key held when the plan on screen was built, or
         * null when that is not known (a fresh load, a mode re-plan). A write
         * that leaves a key where the plan found it cannot change what is
         * visible, so it owes nothing -- see replanIfCondition. */
        plannedGates: null,
        /* A pad press just told us the module's mode may have moved — spend
         * the next rotation stop on the gates rather than waiting for their
         * turn. See vouchLivePress and the gate lane. */
        gatesDue: false,
        /* A write touched a condition key; tick() owes one plan. Coalesced
         * because an encoder sweep is a burst of writes and each one used to
         * buy a full planPages. */
        replanOwed: false,
        /*
         * The exact bytes the plan on screen was built from, and the mode it
         * was built for. Compared against a fresh read to answer "did the
         * DECLARATION move?" without parsing or planning anything.
         *
         * `load` runs on a divider (reloadIfChanged, ~every 8 ticks) so that a
         * module swap or a preset that republishes its contract is noticed
         * while the grid stands on a page. Until now it answered that question
         * by doing the whole job — parse both contract strings, walk the
         * hierarchy, plan every page, resolve each page's viz, hash the result
         * — and then discarding all of it when the fingerprint came back equal,
         * which in a steady state is EVERY time. The fingerprint is taken over
         * `[hierarchy, chainParams, mode]` and nothing else (page_plan.mjs), so
         * the raw bytes of those same three inputs answer identically, and the
         * work above them is dead. Measured on minijv (433 params, 57 levels,
         * the largest in the fleet) that discarded work is ~2.8 ms every 8
         * ticks in node — a third of the tick, and far worse on the device's
         * QuickJS/A72.
         *
         * NOT a cache of visibility: a `visible_if` is driven by a VALUE, which
         * moves without the declaration moving, and the fingerprint has never
         * been able to see that either — `conditionKeys` above is what watches
         * for it, and replanIfCondition/flushReplan re-plan on their own path.
         * This skips only what the fingerprint was already discarding.
         */
        rawHierarchy: null,
        rawChain: null,
        plannedMode: undefined,
        /* Instance copy / clear gesture (hold Copy or Delete, then pick an
         * instance) -- see onEditCc. `editUndo` is the one-level undo. */
        editGesture: null,
        editUndo: null,
        notice: null,
        /* Per-section memory of the sub-page you were last on. Naming a
         * section returns you to the page of it you were using, not to its
         * first page — a jump is a request for a PLACE, and the place you mean
         * is the one you left. It matters most on the modules where it is most
         * tedious to get back (minijv's tone subtrees are 15 pages each).
         * Applies to SECTION jumps only; a fine jog still steps linearly, or
         * you could never walk the set in order. */
        sectionMemory: Object.create(null),
        /* Cursor per MENU page, keyed by page name for the same reason
         * sectionMemory is: a rebuild moves every index. */
        menuCursor: Object.create(null),
        /* Cursor per KNOBS page under LAYOUT_LIST, keyed by page name for that
         * same reason. Indexes knobRows(), not p.keys directly — a sparse page
         * has holes and a list has none, so the row carries the SLOT it came
         * from and every edit is dispatched by slot. */
        knobCursor: Object.create(null),
        /* The entered knob list has handed the jog to the VALUE under the
         * cursor rather than to the row cursor. One flag, not per page: it is
         * cleared on every enter, and nothing reads it unless the page it
         * belongs to is entered. */
        knobEditing: false,
        /*
         * Does this contract's levels get chunked into 8-key grid pages?
         *
         * A property of the CONTRACT, set by load(), not of the layout: the
         * layout is LAYOUT_LIST whenever the screen reader is on or Param View
         * says List, and un-paginating there would rearrange every module's
         * pages behind a preference. Global Settings sets it false because its
         * sections are one scrolling list each. Default true.
         */
        paginate: true,
        /* Every knob currently held, oldest first. See onKnobTouch. */
        touchOrder: [],
        /* ms at which a TURN claimed the header with nothing held, or 0.
         * Only such a claim expires — see TURN_CLAIM_MS. */
        turnClaimMs: 0,
        /* { key, title, options, index, at } while a divable enum is being
         * turned; null otherwise. See ENUM_PEEK_MS and enumPeek().
         *
         * Holds no value of its own — `index` is the knob engine's, which is
         * why the whole overlay costs no IPC read. */
        peek: null,
        /* Module-supplied card drawers, keyed by the declared script spec.
         * A cached `null` means "asked and got nothing", and is never retried —
         * a missing file must not be re-evaluated on every touch. See loadCard. */
        cardFns: {},
        /* Name of the menu page currently ENTERED, or null. */
        menuEntered: null,
        /*
         * The preset browser's live state, per page name.
         *
         * A preset level publishes a COUNT, a current INDEX and the name of
         * whichever preset is selected — there is no way to ask for a list of
         * names, so the page shows the one you are on rather than a window of
         * five. Keyed by page name because a rebuild moves every index, the
         * same reason sectionMemory and menuCursor are.
         */
        preset: Object.create(null),
        /*
         * The runtime item lists — soundfonts, NAM models, JV expansions.
         *
         * Unlike a preset level this one publishes a real LIST, so the page can
         * show five at a time, and scrolling costs nothing: only the click
         * writes. Keyed by page name, like every other per-page memory here.
         */
        items: Object.create(null),
    };

    /*
     * key -> the concrete key on the wire.
     *
     * Identity for an ordinary page. For a page belonging to a CHILD level it
     * resolves the template: minijv's `part_selector` lists `partlevel`, and
     * the DSP serves `sram_part_<n>_partlevel` where n is the child the
     * selector page committed.
     *
     * Only keys ON the current page are resolved -- fullKey is also used for
     * out-of-band reads (ui_hierarchy, chain_params, preset_name), which are
     * not the level's parameters and must pass through untouched.
     *
     * METADATA stays keyed by the BARE name: chain_params declares `partlevel`,
     * not the resolved form, so only the wire key moves.
     */
    const childIndexFor = (level) => {
        const at = s.childIndex[level];
        return (typeof at === "number" && at >= 0) ? at : 0;
    };
    /*
     * The level DEFINITION behind a level name.
     *
     * Pages carry `childLevel` (the object, for resolveChildKey) and `childOf`
     * (the name, for the index cache), and the picker only has the name. Found
     * from the pages rather than from the hierarchy so it cannot disagree with
     * what was actually planned.
     */
    const childLevelDef = (name) => {
        if (!name) return null;
        for (const pg of s.pages) {
            if (pg.level === name && pg.childLevel) return pg.childLevel;
        }
        return null;
    };
    /*
     * Resolve a child-level key against a page — the CURRENT one unless another
     * is named.
     *
     * The optional argument exists for the neighbour-prefetch lane, which reads
     * keys belonging to page ±1. Defaulting to the current page would ask the
     * wire about `synth:tune` for a page serving `synth:part2_tune`: a number
     * read off the wrong parameter, cached under the bare key, with nothing on
     * screen to say so.
     *
     * Same shape as pageLabel(p): the argument defaults to the current page, so
     * the two dozen call sites that genuinely mean "now" are unchanged.
     */
    const childResolve = (key, pg) => {
        const p = pg === undefined ? page() : pg;
        if (!p || !p.childLevel || !Array.isArray(p.keys)) return key;
        if (p.keys.indexOf(key) < 0) return key;
        return resolveChildKey(p.childLevel, childIndexFor(p.level), key) || key;
    };
    const fullKey = (key, pg) => `${s.prefix}:${childResolve(key, pg)}`;
    /*
     * The wire key for a visible_if GATE, resolved the way the evaluator
     * resolves it: against the level that DECLARES the condition, at that
     * level's own child index.
     *
     * fullKey cannot do this. It resolves only a key that is a cell on the
     * current page, and the gate lane reads exactly the keys that are not --
     * so a per-pad gate (`{ param: "type" }` on a `child_prefix: "pad"` level)
     * asked the wire for `synth:type` instead of `synth:pad0_type`, got the
     * chain host's "" for an unknown key, and cached it under `type`: the very
     * slot the evaluator consults first. One pad press and a gate that was
     * right became wrong -- the "number read off the wrong parameter, cached
     * under the bare key" the childResolve note above warns about.
     *
     * A key declared by two levels that resolve it DIFFERENTLY has no single
     * answer; null, and the lane skips it rather than pick one. The evaluator
     * still reads it on demand, which is what it did before the lane existed.
     *
     * ⚠ A GATE IS PER-INSTANCE ONLY WHEN SOMETHING SAYS SO: the level lists
     * the key (the evaluator's own rule, shadow_ui.js hierChildKeyFor), or the
     * module declares the concrete key (`pad0_type` in its chain_params). A
     * child level may gate on a MODULE-WIDE key too: DR32's
     * `ui_engine` says which engine the focused pad runs, sits on no level and
     * is served bare. Expanded, it was read as `synth:pad1_ui_engine`, which
     * nothing serves; "" was cached, the evaluator trusted it, and every
     * engine page vanished on the first pad switch and never came back. With
     * several gated levels at different child indexes it was also "ambiguous"
     * and skipped, so a real change never re-planned either.
     */
    const gateLevelsOf = (key) => {
        const out = [];
        const levels = (s.hierarchy && s.hierarchy.levels) || {};
        const names = (c) => c && typeof c === "object" && String(c.param || c.key || c.param_key || "") === key;
        for (const name of Object.keys(levels)) {
            const lvl = levels[name];
            if (!lvl || typeof lvl !== "object") continue;
            let hit = names(lvl.visible_if);
            if (!hit && Array.isArray(lvl.params)) {
                hit = lvl.params.some((p) => p && typeof p === "object" && names(p.visible_if));
            }
            if (hit) out.push(name);
        }
        return out;
    };
    const gateWireKey = (key) => {
        const levels = (s.hierarchy && s.hierarchy.levels) || {};
        let wire = null;
        const lists = (lvl) => {
            const listed = (k) => (typeof k === "string" ? k : (k && k.key)) === key;
            return (lvl.knobs || []).some(listed) || (lvl.params || []).some(listed);
        };
        const declared = (k) => !!(s.metaIndex && s.metaIndex.keys.indexOf(k) >= 0);
        for (const name of gateLevelsOf(key)) {
            const lvl = levels[name];
            const concrete = resolveChildKey(lvl, childIndexFor(name), key);
            const w = (concrete && (lists(lvl) || declared(concrete))) ? concrete : key;
            if (wire !== null && wire !== w) return null;
            wire = w;
        }
        return `${s.prefix}:${wire === null ? key : wire}`;
    };
    const page = () => s.pages[s.pageIndex] || null;

    /*
     * What the header calls this page.
     *
     * The planned name is the page IDENTITY -- section memory, restorePage and
     * the items state are all keyed by it -- so it must not move. But for a
     * page belonging to a child level it is the wrong thing to SHOW: minijv
     * plans "Edit Parts - 2", where the 2 is the second page OF THE LEVEL, and
     * a user who has just chosen Part 2 reads that as the part. The two
     * numbers collide by coincidence, which is worse than either alone.
     *
     * It did not fit either: 57px against the ~50px the right side gets once
     * the title claims its floor, so it truncated to "EDIT PARTS -" and lost
     * even the wrong number. Reported from the device as exactly that.
     *
     * Numbered among the LEVEL'S OWN knob pages rather than by the planned
     * suffix: the selector took the level's base name, so the first parameter
     * page is planned "- 2" and there is never a "- 1", which would display as
     * "Part 2 - 2" for the FIRST page of Part 2.
     */
    function pageLabel(p) {
        const pg = p || page();
        if (!pg) return null;
        if (!pg.childLevel || pg.kind !== PAGE_KNOBS) return pg.name;
        const i = childIndexFor(pg.level);
        /*
         * A DECLARED name wins outright. `child_names: ["Kick", ...]` already
         * reaches the instance picker through childLabel, so a module that
         * named its pads got "Rim" in the list and "Pad 3" in the header of
         * the page that list opened — the same instance under two names, one
         * of them the one it asked not to be called.
         *
         * Only the NAME is shared, not the fallback NUMBER: childName is split
         * out of childLabel precisely because the picker counts from 1 while
         * childLabel counts from `child_index_base`, and minijv declares no
         * base, so unifying the numbering would renumber its picker.
         */
        const at = i + 1;
        const base = childName(pg.childLevel, i)
            || `${pg.childLevel.child_label || "Item"} ${at}`;
        const siblings = s.pages.filter(
            (q) => q.level === pg.level && q.kind === PAGE_KNOBS);
        const ord = siblings.indexOf(pg);
        return ord > 0 ? `${base} - ${ord + 1}` : base;
    }
    const keyAt = (slot) => {
        const p = page();
        return pageHasKnobs(p) ? (p.keys[slot] || null) : null;
    };
    const metaAt = (slot) => {
        const k = keyAt(slot);
        return k && s.metaIndex ? s.metaIndex.getOrGuess(k) : null;
    };

    /**
     * Point the controller at a component and build its page set.
     * Safe to call repeatedly — it rebuilds only when the declared contract
     * actually changed, and keeps the user's place when it does.
     */
    function load({ slot = 0, component = "synth", prefix, mode, visible,
                    paginate = true } = {}) {
        const nextPrefix = prefix || component;
        /* Carried on the state so the two REPLAN paths (mode change, visible_if
         * change) reach the planner with the same answer as the initial plan.
         * They read s.lastLoadOpts for mode and visible; this is the third
         * thing they must not forget, so it sits beside them. */
        s.paginate = paginate !== false;
        /* Whether we are re-reading the SAME component decides what an
         * unresolved read may keep — see below. */
        const sameComponent = (s.slot === slot && s.component === component && s.prefix === nextPrefix);
        s.lastLoadOpts = { mode, visible };
        /* A different component may well implement is_loading even if the last
         * one did not, so the latch is per-component, not per-session. */
        if (!sameComponent) s.isLoadingSupported = null;
        /* Likewise "we gave up on this one" — a new component gets a clean
         * slate, and the retry budget below is already per-component. */
        if (!sameComponent) s.contractGaveUp = false;
        /* A different component is a different set of voices, so the index we
         * last adopted names nothing here. Re-seeding to null is what lets the
         * first answer from the NEW component navigate — arriving on the voice
         * it says is focused is right; it is only the REPEATS that must do
         * nothing. Deliberately not cleared on a same-component re-plan: the
         * user is still standing where they navigated to. */
        if (!sameComponent) s.voiceLatch = null;
        s.slot = slot;
        s.component = component;
        s.prefix = nextPrefix;

        /*
         * A contract read has three answers and only two of them are the same
         * thing (see planPages): JSON is a declaration, "" is "I declare none",
         * and null is "the channel would not answer". The last one is not news
         * about the module, so nothing here may be derived from it.
         *
         * Reads fail legitimately — granny loads a WAV synchronously on the
         * thread that serves param requests, so the read the UI issues on the
         * way back from its file browser times out at 100 ms. What was wrong was
         * treating that silence as "this module has no hierarchy" and
         * paginating chain_params, which put granny's `sample_path` on knob 1.
         */
        const rawHierarchy = getParam(`${s.prefix}:ui_hierarchy`);
        if (rawHierarchy === null || rawHierarchy === undefined) {
            /* A fresh failure gets a fresh retry budget; a repeat one does not,
             * or a channel that never answers would retry forever. */
            if (!s.contractUnresolved) s.contractRetries = 0;
            s.contractUnresolved = true;
            /* Do not latch: the retry loop owns this until the read lands. */
            s.metaSettled = false;
            /* Deliberately NOT read: chain_params on its own cannot produce a
             * plan we are willing to show, so asking for it would just be a
             * second doomed round trip on a channel already refusing. */
            if (sameComponent) {
                /*
                 * Keep the page set we already had.
                 *
                 * The component has not changed, so the plan on screen is still
                 * the plan this component declared — it is stale by at most the
                 * retry interval, and stale-but-right beats a page built from a
                 * failure. The granny case is exactly this: the plan we keep is
                 * byte-identical to the one that arrives.
                 */
                return false;
            }
            /*
             * A DIFFERENT component, though, we know nothing about — keeping the
             * previous one would show one module the other module knobs. Show
             * nothing until the read lands.
             */
            flushDueWritesUnconditionally();
            s.pages = [];
            s.fingerprint = null;
            s.hierarchy = null;
            s.chainParams = null;
            /* With the contract itself dropped, the bytes it was read from name
             * nothing — leaving them would let the NEXT read short-circuit
             * against a plan that no longer exists. */
            s.rawHierarchy = null;
            s.rawChain = null;
            s.plannedMode = undefined;
            s.metaIndex = null;
            s.conditionKeys = new Set();
            /* flushDueWritesUnconditionally() above may have marked a plan owed
             * against the conditionKeys being cleared here. */
            s.replanOwed = false;
            s.values = Object.create(null);
            s.cursor = 0;
            s.pageIndex = 0;
            s.metaRetries = 0;
            s.isLoadingSupported = null;
            s.knobStates = Object.create(null);
            s.lastWriteMs = Object.create(null);
            s.pendingWrite = Object.create(null);
            return true;
        }
        s.contractUnresolved = false;
        s.contractRetries = 0;
        s.contractGaveUp = false;

        /*
         * SAME BYTES AS THE PLAN ON SCREEN? Then `parse` would return an object
         * equal to the one already in hand, and re-deriving everything from it
         * is waste. Reusing the object rather than re-parsing also restores
         * `fingerprintOf`'s identity memo, which is defeated by a fresh parse
         * on every reload and so re-hashed the whole contract each time.
         *
         * `sameComponent` is part of it because the bytes alone do not identify
         * a module: two slots can hold the same one, and the plan must still be
         * rebuilt against the new prefix.
         */
        const declSame = sameComponent && s.rawHierarchy !== null
                      && rawHierarchy === s.rawHierarchy && !!s.hierarchy;
        const hierarchy = declSame ? s.hierarchy : parse(rawHierarchy);
        /*
         * Seed the active mode FROM THE MODULE.
         *
         * A mode re-roots the whole walk, and nobody was telling us which one
         * the module is in — no caller passes `mode` on entry, so the planner
         * fell back to modes[0] and a MiniJV sitting in Performance planned
         * its patch tree until you found the Mode page and picked Performance
         * by hand. (It was invisible before mode gating landed, because both
         * trees were planned regardless.)
         *
         * Cost is one read, once, and only for a module that declares `modes`
         * — minijv is the only one in the fleet. After that `mode` is carried
         * in lastLoadOpts, so a re-read never happens and the user`s own
         * choice on the Mode page stays authoritative.
         *
         * A FAILED read seeds nothing and latches nothing: leaving it unset
         * means the next reload asks again, where writing modes[0] in would
         * be indistinguishable from the module having answered "patch".
         */
        let activeMode = mode;
        if (activeMode === null || activeMode === undefined) {
            const modes = (hierarchy && Array.isArray(hierarchy.modes)) ? hierarchy.modes : null;
            if (modes && modes.length) {
                const raw = getParam(`${s.prefix}:${hierarchy.mode_param || "mode"}`);
                if (raw !== null && raw !== undefined && String(raw) !== "") {
                    activeMode = pickMode(raw, modes);
                    if (s.lastLoadOpts) s.lastLoadOpts.mode = activeMode;
                } else {
                    /* Nothing is seeded, so the planner falls back to the first
                     * mode — and without this the plan SETTLES on that fallback
                     * and never asks again, which is the latch this branch
                     * exists to avoid. minijv is exactly the module whose reads
                     * time out while it loads, so this is the likely path, not
                     * the exotic one. */
                    armContractSettle();
                }
            }
        }
        /*
         * A chain_params read can fail the same way a ui_hierarchy read can,
         * and it is the same defect one key over.
         *
         * null is "the channel would not answer", "" is "nobody serves this
         * key". Collapsing them parsed a TIMEOUT as "this module declares no
         * chain_params", rebuilt the metaIndex from the hierarchy alone, and
         * every knob lost its name — permanently, because for a contract with
         * no enum placeholder nothing ever reads again.
         *
         * The hierarchy answered, so the plan is sound; only the metadata is
         * missing. Keep the metadata we already had, and let the settle below
         * fetch it again.
         */
        const rawChain = getParam(`${s.prefix}:chain_params`);
        const chainFailed = (rawChain === null || rawChain === undefined);
        const chainSame = declSame && !chainFailed
                       && rawChain === s.rawChain && s.chainParams !== null;
        const chainParams = chainFailed
            ? (sameComponent ? s.chainParams : null)
            : (chainSame ? s.chainParams : parse(rawChain));
        if (chainFailed && sameComponent) armContractSettle();

        /*
         * NOTHING THE PLAN IS MADE OF MOVED — so the plan on screen IS the
         * plan, and the rest of this function would compute it again only to
         * throw it away at the fingerprint compare below.
         *
         * The three tests are exactly the three inputs the fingerprint is taken
         * over, which is what makes this equivalent rather than approximate:
         * same hierarchy bytes, same chain_params bytes, same mode => same
         * `planned.fingerprint` => `return false` with nothing adopted. A
         * chain_params read that FAILED is deliberately not a match: the
         * retained metadata is what we keep, but the settle armed above wants
         * another look, and short-circuiting here would latch the failure.
         *
         * Everything this skips is pure: planPages has no side effect the
         * caller keeps when the fingerprint matches, and the metaIndex, the
         * child aliases and the warm are all below the compare already.
         */
        if (declSame && chainSame && s.fingerprint !== null && activeMode === s.plannedMode) {
            return false;
        }

        /* What the plan below is built from, recorded BEFORE the fingerprint
         * compare can return: a reload that re-parsed to the same fingerprint
         * still read these exact bytes, and the next one must compare against
         * them or it re-parses forever. */
        s.rawHierarchy = rawHierarchy;
        if (!chainFailed) s.rawChain = rawChain;
        s.plannedMode = activeMode;

        const planned = planPages({ hierarchy, chainParams, mode: activeMode, visible,
                                    trailingMenus: trailingMenus(), paginate: s.paginate });
        /* Retained so a visibility re-plan costs no extra device reads. */
        s.hierarchy = hierarchy;
        s.chainParams = chainParams;

        if (planned.fingerprint === s.fingerprint) return false;

        const oldPages = s.pages;
        const oldIndex = s.pageIndex;
        s.pages = planned.pages;
        s.fingerprint = planned.fingerprint;
        s.metaIndex = buildMetaIndex({ hierarchy, chainParams });
        s.conditionKeys = planned.conditionKeys || new Set();
        s.plannedGates = null;
        /* A fresh plan with fresh conditionKeys: a debt raised against the
         * OLD ones is paid, and honouring it on the next tick would re-plan
         * this component for a gate that belonged to another. */
        s.replanOwed = false;
        /* A rebuild mid-turn must not silently drop a throttled write that
         * hasn't reached the device yet. */
        flushDueWritesUnconditionally();
        s.values = Object.create(null);
        s.cursor = 0;
        s.metaRetries = 0;
        s.metaSettled = false;
        s.knobStates = Object.create(null);
        s.lastWriteMs = Object.create(null);
        s.pendingWrite = Object.create(null);
        /* A rebuild after a module finishes loading shifts every index, so land
         * by name rather than by position; a first load lands on a grid. */
        s.pageIndex = oldPages.length ? reanchor(oldPages, oldIndex, s.pages) : firstGrid(s.pages);
        /* A restore that could not be honoured yet gets its chance here.
         * See restorePage(): the pages may not have existed when the caller
         * asked. */
        applyPendingRestore();
        /* Before the warm, so the first reads already know each key's real
         * declaration -- acceptValue repairs a GUESSED range from the first
         * value it sees, and a guess repaired that way would then look
         * settled and never be revisited. */
        installChildAliases();
        /* Before anything is drawn, never from tick() — see warmCurrentPage.
         * s.values was cleared above, so this is the page's whole set. */
        warmCurrentPage();
        announcePageChange();
        return true;
    }

    /**
     * Every cached value is now wrong — re-read the page.
     *
     * For a change made to the module from OUTSIDE this controller while the
     * grid is standing on a page. The snapshot recall is the case: it writes
     * `<prefix>:state` for every position at once, so every value the grid
     * holds describes the sound from before the gesture.
     *
     * Nothing reads on the draw path — values arrive on touch-down, on the
     * rotation, or in the entry warm — which is why a stale cache is not
     * merely a late repaint. `onKnobTurn` steps FROM the cached value, so the
     * first knob move after a recall departed from the pre-recall number and
     * wrote the tweak back over the thing that had just been restored.
     * Reported from hardware as "my next knob move is from the pre-restore
     * state".
     *
     * The User Presets VIEW does not need this: it re-enters the grid, which
     * replans and re-warms. An in-grid preset PAGE does, because it never
     * leaves -- see stepPreset, which drops the same two maps directly. A
     * recall needs it because it happens under your hands with no re-entry at
     * all.
     *
     * Drops the same three maps a child-instance change drops, for the same
     * reason and with the same caveat: `pendingWrite` is deliberately FLUSHED
     * rather than discarded, because a write still in flight belongs to the
     * user's own gesture and dropping it cancels it. Then re-warms, bounded
     * the way every other warm here is, so a module that has stopped
     * answering costs one timeout rather than a page of them.
     */
    function revalue() {
        flushDueWritesUnconditionally();
        s.values = Object.create(null);
        s.knobStates = Object.create(null);
        s.pendingWrite = Object.create(null);
        warmCurrentPage();
    }

    /**
     * Land on the page with this NAME, now or as soon as it exists.
     *
     * The caller (returnToParamPagesFromEditor) knows which page you left; it
     * cannot know whether the pages are back yet. Coming out of granny's file
     * browser they are NOT: granny loads the WAV synchronously inside
     * set_param, on the SPI thread that also serves param reads, so the
     * contract read right after a sample selection times out and planPages
     * refuses to invent pages from a failed read. The old restore looked once,
     * found an empty list, and silently gave up -- which is why choosing a
     * sample dropped you on page 1 instead of the page you were on.
     *
     * So the request is REMEMBERED and re-applied whenever the page set is
     * (re)planned. It is one-shot: once honoured, or once the user has moved
     * somewhere themselves, it is dropped rather than fighting them.
     */
    /*
     * `enter` says whether the door OPENS on arrival, and the caller decides
     * because only the caller knows why we came back.
     *
     * A door you were SENT to opens; a door you FINISHED with closes. Backing
     * out of a browser without choosing anything never really left the menu,
     * so it returns you inside it. Completing the thing you came for — loading
     * a preset, saving one — is done, so it hands the jog back to paging.
     * Deleting is management: you are likely to do more of it, so it stays in.
     *
     * Default false, which is what this did before the option existed.
     */
    function restorePage(name, { enter = false } = {}) {
        s.restoreName = (typeof name === "string" && name) ? name : null;
        s.restoreEnter = !!enter;
        applyPendingRestore();
    }

    function applyPendingRestore() {
        if (!s.restoreName) return;
        const pages = s.pages || [];
        for (let i = 0; i < pages.length; i++) {
            if (pages[i] && pages[i].name === s.restoreName) {
                s.pageIndex = i;
                s.restoreName = null;
                /*
                 * Open the door only when the CALLER said to — see restorePage.
                 *
                 * This used to open on every restore, on the reasoning that an
                 * arrival you asked for should not need a second gesture. That
                 * is right for backing out of a browser without choosing
                 * anything (reported from hardware: Load... with nothing saved,
                 * then Back, left the jog outside the menu you had just come
                 * from) and for a delete, which is management you are likely to
                 * continue. It is wrong for finishing: after loading or saving
                 * a preset you are done with the menu and want the jog back.
                 *
                 * Entering costs nothing and writes nothing either way — a
                 * preset browser auditions on TURN, not on entry. A knob page
                 * is not a door, so the ordinary come-back-where-I-was restore
                 * is unaffected whatever the caller asks for.
                 */
                if (s.restoreEnter && isDoor(page()) && !menuEntered()) enterMenu();
                else if (!s.restoreEnter && menuEntered()) exitMenu();
                return;
            }
        }
        /* Not there yet. Left armed for the next plan -- unless the contract
         * has settled, in which case the page genuinely does not exist and
         * waiting forever would hijack a later navigation. */
        if (s.metaSettled) s.restoreName = null;
    }

    /** Poll for a contract that changed underneath us (async ROM/sample loads). */
    function reloadIfChanged(opts) {
        return load({ slot: s.slot, component: s.component, prefix: s.prefix, ...opts });
    }

    /**
     * A selection was made: the contract it publishes comes due shortly.
     *
     * Idempotent and re-arming, which is the whole point — every detent of a
     * jog through a long list pushes the deadline out, so the read happens
     * once, when the hand stops.
     */
    function armContractSettle() {
        s.contractDirtyAt = now() + CONTRACT_SETTLE_MS;
        s.contractSettleTries = 0;
        /* Both agreeing readings must post-date THIS deadline. */
        s.contractSettleLastFp = null;
        /* Where a module DOES implement is_loading, its ready edge fires first
         * and this deadline finds nothing left to change. Cheap either way. */
        s.metaSettled = false;
        s.metaRetries = 0;
    }

    /**
     * Does the contract we just read still describe a module mid-load?
     *
     * schwung-airwindows answers "[]" for the entire dlopen window, because
     * its param cache is filled from the plugin pointer and that pointer is
     * NULL until the load completes (clap_fx.cpp:342-343, 914-916). The chain
     * host now treats "[]" as no answer and substitutes the module.json
     * fallback, which for that module is a single `plugin_id`. Both shapes
     * mean the same thing and neither is the contract we are waiting for.
     *
     * Asked as "does anything on the knob page have declared metadata" rather
     * than by naming either shape, so a third module that degrades a third way
     * is covered without being enumerated.
     */
    function contractLooksUnsettled() {
        if (!s.metaIndex) return true;
        const p = s.pages.find((q) => q && q.kind === PAGE_KNOBS && (q.keys || []).length);
        if (!p) return false;
        return p.keys.every((k) => !k || s.metaIndex.getOrGuess(k).guessed);
    }

    /**
     * Does this component serve `is_loading`, asked at most once per component?
     *
     * An unserved key answers "" — the shim replies with an error and a zeroed
     * buffer — and only an unclaimable channel answers null. So one probe
     * settles it forever: "1"/"0" is a module that implements it, anything
     * else is one of the many that do not, and we never ask again.
     *
     * Only ever consulted while a settle is already pending, so a component
     * nobody selects anything on never spends this read at all.
     */
    function isLoadingSays() {
        if (s.isLoadingSupported === false) return null;
        const raw = getParam(`${s.prefix}:is_loading`);
        if (raw === null || raw === undefined) return null;   /* claim failed */
        if (raw !== "1" && raw !== "0") { s.isLoadingSupported = false; return null; }
        s.isLoadingSupported = true;
        return raw;
    }

    /**
     * Re-read a contract a selection made stale, once it has settled.
     *
     * Returns true when it spent a read.
     *
     * Deciding it HAS settled takes two readings that agree, and both of them
     * must be taken AFTER the deadline. Comparing the first reading against
     * the fingerprint from before the write is the tempting shortcut — it
     * settles a static module in a single probe — but it settles WRONGLY
     * whenever the module load lands just after that first probe, which is the
     * original bug rediscovered one layer up.
     *
     * `is_loading` is the fast path and never the mechanism: while it says "1"
     * a probe costs one cheap read and no contract read at all. It is not
     * allowed to shorten the confirmation — see the note at the bottom.
     */
    function maybeSettleContract(reload) {
        if (!s.contractDirtyAt || now() < s.contractDirtyAt) return false;
        /*
         * Never rebuild under a hand that is on a knob. A rebuild drops
         * s.values and resets the read cursor, so doing it mid-turn makes the
         * cell the user is holding blink back to "--". Deferred, not dropped.
         */
        if (s.touchOrder.length) {
            s.contractDirtyAt = now() + CONTRACT_SETTLE_MS;
            return false;
        }
        /* A failed read has its own bounded retry, which owns this state until
         * it lands; two loops re-reading the same key would just race. */
        if (s.contractUnresolved) return false;

        const rearm = () => { s.contractDirtyAt = now() + CONTRACT_SETTLE_MS; };
        s.contractSettleTries++;
        const capped = s.contractSettleTries >= CONTRACT_SETTLE_RETRIES;

        const loading = isLoadingSays();
        if (loading === "1" && !capped) { rearm(); return true; }

        reload();
        const fp = s.fingerprint;

        if (capped) { s.contractDirtyAt = 0; return true; }
        /* Still describing a module mid-load: keep probing, never plan from it. */
        if (contractLooksUnsettled()) { rearm(); return true; }
        /*
         * Two post-deadline readings that agree — including when is_loading
         * just said "0".
         *
         * Letting a "0" stand in for the second reading was tried and is
         * wrong: a module can report ready while its contract is still the
         * previous one (the fleet fake does exactly this), and then the fast
         * path settles on the stale answer — the original bug, restored by the
         * thing meant to avoid it. is_loading may spend FEWER reads; it may
         * never remove a confirmation.
         */
        if (s.contractSettleLastFp === fp) { s.contractDirtyAt = 0; return true; }
        s.contractSettleLastFp = fp;
        rearm();
        return true;
    }

    /**
     * Is any enum on the current page still showing a placeholder?
     *
     * A module that is still loading publishes a stand-in option set — exactly
     * one entry wrapped in parentheses, "(loading)" — or no options at all.
     * Those are the two shapes worth waiting for; anything else is a real,
     * settled declaration.
     */
    function metaUnsettled() {
        const p = page();
        if (!p || p.kind !== PAGE_KNOBS || !s.metaIndex) return false;
        for (const key of p.keys) {
            if (!key) continue;   /* an authored hole: getOrGuess throws on null */
            const meta = s.metaIndex.getOrGuess(key);
            if (meta.kind !== KIND_ENUM) continue;
            const o = meta.options;
            if (!o) return true;
            if (o.length === 1 && /^\(.*\)$/.test(String(o[0]))) return true;
        }
        return false;
    }

    /**
     * Bounded, latching re-resolve of late metadata.
     *
     * Costs one contract read per interval while something is unsettled and
     * NOTHING once it settles or the retry budget runs out — a module whose
     * enum legitimately reads "(none)" must not make us poll forever.
     */
    function maybeResettle(reload) {
        /*
         * Never LATCH on a contract we could not read.
         *
         * metaUnsettled() inspects the page we are holding, and while the read
         * is failing that page is either the previous component or nothing at
         * all — "looks complete" would be a verdict about the wrong data, and
         * once it sets metaSettled nothing ever reads again. That latch is why
         * the granny symptom survived until a full teardown of the controller
         * rather than clearing itself a frame later. The contract retry below
         * owns this state until the read lands.
         */
        if (s.contractUnresolved) return false;
        if (s.metaSettled || s.metaRetries >= META_RETRY_LIMIT) return false;
        if (!metaUnsettled()) { s.metaSettled = true; return false; }
        s.metaRetries++;
        return reload();
    }

    /**
     * Bounded re-try of a contract read that FAILED.
     *
     * One read per CONTRACT_RETRY_INTERVAL_TICKS while unresolved, capped, and
     * nothing at all once it lands — the grid cannot recover on its own
     * otherwise, because there is no page to hang the ordinary read cursor on.
     */
    function maybeReresolveContract(reload) {
        if (!s.contractUnresolved) return false;
        if (s.contractRetries >= CONTRACT_RETRY_LIMIT) {
            /* Given up. Stop CLAIMING to be mid-resolve: the host holds the
             * screen while this is true, and holding it forever on a component
             * that will never answer is worse than running the ordinary
             * no-drawable-page fallback.
             *
             * Giving up the SCREEN is not giving up the COMPONENT, though —
             * those were the same thing until 2026-08 and that is the bug.
             * A slow probe keeps running so the page comes back on its own. */
            s.contractUnresolved = false;
            s.contractGaveUp = true;
            return false;
        }
        s.contractRetries++;
        return reload();
    }

    /* ------------------------------------------------------------ reading */

    /**
     * One read per tick, cycling the current page. Values arrive over several
     * frames rather than stalling one — the whole point of the cursor.
     */
    /**
     * Catches the case a per-detent flush in onKnobTurn cannot: the hand
     * pauses mid-turn (still touching, so no release event either) with a
     * value sitting in pendingWrite from the last detent before the pause.
     * Nothing else would ever write it out. Cheap when there is nothing
     * pending — the common case — since it is only object-key iteration.
     */
    /* A write made under a held step goes out as a P-LOCK on THAT step,
     * whenever it finally goes and whatever the shim currently thinks is held.
     * See the stamp in the turn handler. */
    /*
     * THE ONE WRITER FOR A VALUE THE USER JUST MADE, and both branches of the
     * turn go through it.
     *
     * A write made under a held step NAMES that step. The alternative -- a
     * plain component write, converted shim-side from whatever step is held
     * when it ARRIVES -- is a race the UI always loses on the release: the
     * shim clears `held_step` on the SPI frame carrying the note-off, while
     * the UI reacts to the detent up to a tick later. Stamping only the
     * DEBOUNCED path fixed the long gaps and left the short ones: measured,
     * every gap of 6 frames or more came clean while 0-5 still leaked, 5/5,
     * because those take the immediate branch below. The discriminating
     * experiment was two detents one frame apart -- the base carried detent
     * ONE's value and the lock carried detent TWO's, which is precisely an
     * unstamped immediate write beside a stamped pended one.
     */
    function writeUserValue(key, wire, step) {
        if (step === undefined || step === null || step < 0) {
            setParam(fullKey(key), wire);
            return;
        }
        const fk = fullKey(key);
        const colon = fk.indexOf(":");
        if (colon <= 0) { setParam(fk, wire); return; }
        setParam("lanes:plock_step",
                 fk.substring(0, colon) + " " + fk.substring(colon + 1) +
                 " " + step + " " + wire);
    }

    function sendPending(key) {
        const step = s.pendingStep[key];
        delete s.pendingStep[key];
        writeUserValue(key, s.pendingWrite[key], step);
    }

    function flushDueWrites() {
        const t = now();
        for (const key in s.pendingWrite) {
            if (t - (s.lastWriteMs[key] || 0) < SETPARAM_THROTTLE_MS) continue;
            if (s.releaseTurnMs[key] !== undefined) {
                if (keyUnderFinger(key)) continue;
                if (t - s.releaseTurnMs[key] < RELEASE_COMMIT_IDLE_MS) continue;
                delete s.releaseTurnMs[key];
            }
            sendPending(key);
                replanIfCondition(key);
            s.lastWriteMs[key] = t;
            delete s.pendingWrite[key];
        }
    }

    /** Every pending write, ignoring the throttle window — a rebuild (module
     * swap, visible_if re-plan) must never silently drop one. */
    function flushDueWritesUnconditionally() {
        for (const key in s.pendingWrite) {
            sendPending(key);
                replanIfCondition(key);
        }
    }

    /* Give up a header claim made by a turn once the hand has moved on. Held
     * knobs are exempt: their claim ends with the note-off. */
    function expireTurnClaim() {
        if (!s.turnClaimMs || s.touchOrder.length) return;
        if (now() - s.turnClaimMs < TURN_CLAIM_MS) return;
        s.turnClaimMs = 0;
        s.touched = -1;
    }

    /**
     * One uncached key belonging to an adjacent page, as `{key, page}` — or
     * null when both neighbours are warm, which is the steady state.
     *
     * Returns the PAGE as well as the key because fullKey resolves a
     * child-level template against whichever page is passed, defaulting to the
     * current one; a bare key would be resolved against the wrong level.
     *
     * Held off for one full pass after a page change: the page you have just
     * ARRIVED on is the one whose values are on screen, and it must not have
     * to share the rotation with a page nobody is looking at yet.
     *
     * Held off entirely while anything is settling — a settle window means a
     * knob is under a finger, and that key's own refresh is what the rotation
     * is for. Both are HOLDS, not cancellations: the lane resumes on its own,
     * which is a thing "no reads happened" cannot distinguish from a lane that
     * is switched off, so the test pairs each with a positive control.
     *
     * TWO OF THE GUARDS BELOW ARE DEFENCE, NOT BEHAVIOUR, and the test cannot
     * kill a mutant of either — recorded so the next reader does not take the
     * survival for a coverage hole. Dropping `q.kind !== PAGE_KNOBS` changes
     * nothing today because every non-knob page carries `keys: []`; dropping
     * the `cur.keys` skip changes nothing because a key on the current page is
     * either already in s.values or about to be read by the ordinary rotation.
     * Both are kept so that a page kind which one day grows a `keys` array, or
     * a level that repeats a key across a page break, cannot quietly make the
     * lane read the screen back to itself.
     */
    /**
     * Take a value off the wire into `s.values`. Returns true if it was kept.
     *
     * ONE definition, because the tri-state here is three rules deep and every
     * one of them was a shipped bug: a failed read is not a value, `""` is a
     * MISS for a number or an enum (a key nobody serves answers `""`, and
     * `Number("") === 0` put a silent zero on the slot-settings Volume knob),
     * and `""` is a VALUE for an opaque key (an empty filepath is the module
     * saying NONE). The read cursor and the entry warm below both go through
     * this rather than each carrying a copy — a second copy is how one of them
     * ends up disagreeing about `""` the first time either is touched.
     *
     * The condition re-plan lives here too, keyed on the value actually
     * CHANGING. It has to: a warm that stored a condition key without replanning
     * would leave the rotation reading the same value later, seeing no change,
     * and never revealing the pages that key gates.
     */
    function acceptValue(key, raw, meta) {
        if (raw === null || raw === undefined) return false;
        if (raw === "" && meta.kind !== KIND_OPAQUE) return false;

        /* First successful read repairs a guessed range, once — and teaches an
         * enum which wire format its plugin speaks. This is THE read detection
         * is allowed to use: it comes from the device, it is already being
         * made, and it keeps arriving, so a verdict is never derived from a
         * value the grid itself wrote. See learnEnumWireFormat. */
        learnEnumWireFormat(meta, raw);
        if (meta.guessed) {
            const patch = inferFromValue(meta, raw);
            if (patch) Object.assign(meta, patch);
            delete meta.guessed;
        }
        /* A change to a key that gates visibility re-plans the page set: the
         * params it hides or reveals are not otherwise reachable. */
        const changed = s.values[key] !== raw;
        s.values[key] = raw;
        if (changed) replanIfCondition(key);
        return true;
    }

    /**
     * Read the page we are about to SHOW, before the first frame is drawn.
     *
     * THE FIRST PAGE OF A COMPONENT CANNOT BE PREFETCHED. The neighbour lane
     * warms pages ±1, and nothing is adjacent to a page set that does not exist
     * yet — so on entry the rotation filled the page one key per tick, ~9 ticks
     * (~150ms), and every cell drew a confidently WRONG picture until its value
     * landed. Reported from the device: *"all of the controls up for a frame or
     * so with the wrong value before snapping to the right one"*.
     *
     * **It snaps together rather than filling in cell by cell because of the
     * viz groups.** obxd's Main page draws a filter curve from four keys and an
     * ADSR from four more, so a graphic stays visibly wrong until its LAST
     * member arrives and then the whole thing jumps. Rendered, frame 0 has the
     * filter curve collapsed into the bottom-left corner and the envelope as a
     * spike at the left edge. That is the same rule `observeLanded` enforces one
     * layer down — a read that did not answer must not become a picture — and
     * suppressing the ANIMATION did not stop the placeholder being DRAWN.
     *
     * So this is called from the load path, not from `tick()`: the controller is
     * built during input handling and the draw happens on a later frame, so a
     * warm here lands before anything is shown, while a warm on the tick would
     * always be one frame late — and one frame late is the whole bug.
     *
     * COST: ~8 reads at ~2.8ms, so ~23ms once, on a gesture that is already a
     * module transition. That is under two frames against 150ms of wrong
     * picture. The rotation would have made these same reads anyway; this only
     * moves them ahead of the first draw.
     *
     * **It stops at the FIRST failed read, and that bound is the point.** A
     * module that is not answering yet — minijv and osirus are the two slowest
     * in the fleet — costs one timeout here instead of eight, and the ordinary
     * rotation retries for free. Without the bound, entry to a slow module
     * would stall on eight dead reads, which is a far worse failure than the
     * flash this removes.
     *
     * IT RUNS ON EVERY PAGE CHANGE TOO, and the first version of this did not
     * — "deliberately NOT applied on every page change: the lane already keeps
     * neighbours warm, so a jog finds them cached". **Measured, that is false
     * at any speed a hand actually jogs.** The lane fires on ONE stop of a
     * ~10-stop rotation, so it warms one neighbour key per ~10 ticks: eight
     * keys is ~80 ticks, plus the 12-tick hold. Dwell on a page before jogging
     * on, against a 3 x 8-knob module:
     *
     *     dwell  200ms -> 1/8 known on arrival, 153ms of fill-in
     *     dwell  500ms -> 3/8
     *     dwell 1000ms -> 6/8
     *     dwell 1500ms -> 8/8, correct on frame 1
     *
     * So the lane only wins if you sit on a page for a second and a half.
     * Reported from the device as *"i still see it ... just going from one page
     * to another slowly"* — which is exactly the 200-1000ms band.
     *
     * The old objection was that blocking here puts "a hitch on the exact
     * gesture the lane exists to smooth". The measurement answers it: the
     * alternative is not a smooth gesture, it is 153ms of WRONG PICTURE, and
     * ~22ms of nothing is better than that. The lane still earns its keep — it
     * makes this call free whenever it has kept up, which is what turns a
     * per-hop cost into an occasional one.
     */
    function warmCurrentPage() {
        if (!s.metaIndex) return 0;
        let reads = 0;
        /*
         * TWO passes, because acceptValue can re-plan underneath us: a
         * condition key gates which params are visible, so storing one can
         * swap the page we are standing on for a different set of keys, and a
         * single pass would then have warmed the page we left. The second pass
         * costs nothing in the normal case — every key is already in s.values,
         * so it makes no reads at all — and bounding it at two means a pair of
         * condition keys that keep re-planning cannot spin here.
         */
        for (let pass = 0; pass < 2; pass++) {
            const p = page();
            if (!p || p.kind !== PAGE_KNOBS || !Array.isArray(p.keys)) return reads;
            let readsThisPass = 0;
            for (const key of p.keys) {
                if (!key) continue;
                if (key in s.values) continue;
                const raw = getParam(fullKey(key, p));
                reads++; readsThisPass++;
                /* A failed read means the module is not serving yet. Stop —
                 * see above. `""` is NOT a failure: acceptValue decides what
                 * it means per kind, and the walk carries on either way. */
                if (raw === null || raw === undefined) return reads;
                acceptValue(key, raw, s.metaIndex.getOrGuess(key));
            }
            if (!readsThisPass) break;
        }
        return reads;
    }

    /**
     * Drop everything cached for a child level, because it belonged to the
     * instance we just left.
     *
     * The same cell now addresses a different pad, so its cached value, its
     * pending write and its knob state are all about the previous one. Leaving
     * them puts the old instance's numbers under the new instance's labels,
     * which is the bug this exists to prevent -- and the pending write is the
     * dangerous one: it would land on the NEW instance.
     */
    /**
     * Point each child page's GENERIC keys at the focused instance's
     * declaration.
     *
     * A child level lists `start`; the module declares `p01_start` … and
     * nothing called `start`. Without this the metadata falls to getOrGuess and
     * becomes a plain 0..1 float, which is a STRUCTURE guess: mrdrums Sample
     * Start lost `wav_position` and its `filepath_param` and drew as a bare
     * knob instead of the waveform. Reported from the device as exactly that.
     *
     * Re-run on every index change, because the borrowed declaration carries
     * instance-specific cross-references -- `filepath_param` has to follow from
     * `p01_sample_path` to `p05_sample_path` or the waveform keeps drawing the
     * previous pad's file.
     *
     * Cheap and pure: no reads, just Map writes over the keys of child pages.
     */
    function installChildAliases() {
        if (!s.metaIndex || typeof s.metaIndex.setAlias !== "function") return;
        for (const pg of s.pages) {
            if (!pg.childLevel || !Array.isArray(pg.keys)) continue;
            const i = childIndexFor(pg.level);
            for (const k of pg.keys) {
                if (!k) continue;
                const concrete = resolveChildKey(pg.childLevel, i, k);
                /* A passthrough override resolves to itself -- that is how a
                 * level's GLOBAL keys stay global -- and aliasing a key to
                 * itself is a no-op setAlias already refuses. */
                if (concrete) s.metaIndex.setAlias(k, concrete);
            }
        }
    }

    function dropChildLevelCache(levelName) {
        /* The borrowed metadata belonged to the instance we just left -- above
         * all filepath_param, which still names the previous pad's file. */
        installChildAliases();
        /*
         * ...EXCEPT THE SELECTOR ITSELF.
         *
         * `child_index_param` is not per-instance data -- it is the control
         * that CHOOSES the instance, and it holds the same value before and
         * after the change it just caused. Clearing it destroys the state of
         * the knob under the user's hand mid-gesture: the accumulator and the
         * cached value both vanish, so the next detent has no value to step
         * from and writes nothing.
         *
         * The symptom is exact and was reproduced before it was fixed: eight
         * detents on Current Pad produced ONE write. You could move one pad and
         * then the control was dead. Reported from the device as not being able
         * to reach other pads.
         *
         * `pendingWrite` is the sharpest edge of the three: the write that is
         * still in flight IS the one that moved the focus, so dropping it
         * cancels the user's own gesture.
         */
        const idxParam = childIndexParam(childLevelDef(levelName));
        for (const pg of s.pages) {
            if (pg.level !== levelName || !Array.isArray(pg.keys)) continue;
            for (const k of pg.keys) {
                if (k === idxParam) continue;
                delete s.values[k];
                delete s.pendingWrite[k];
                delete s.knobStates[k];
            }
        }
        /* ...and the level's own per-instance GATES, which live on no page, so
         * the loop above never sees them. The gate lane caches them under the
         * generic key the evaluator asks for; left in place, the pad we just
         * left would go on deciding what the new pad's pages are. Marked due
         * so the new instance's answer is read rather than waited for.
         * Deliberately wider than gateWireKey's per-instance test: a
         * module-wide gate on this level (DR32's `ui_engine`) can move with
         * the focus too, so it is dropped and marked due with the rest. Only
         * reached when a GATED level's own index moves (an instance pick);
         * a module-driven focus change is marked due by
         * syncChildIndexFromModule regardless. */
        const lvlDef = s.hierarchy && s.hierarchy.levels && s.hierarchy.levels[levelName];
        if (lvlDef && s.conditionKeys) {
            for (const k of s.conditionKeys) {
                if (!resolveChildKey(lvlDef, 0, k)) continue;
                if (gateLevelsOf(k).indexOf(levelName) < 0) continue;
                delete s.values[k];
                s.gatesDue = true;
            }
        }
        s.cursor = 0;
        /*
         * ...and read the new instance NOW, before anything is drawn.
         *
         * Dropping the values is right -- they belong to the pad we just left
         * -- but the rotation refills one key per tick, so every cell rendered
         * `--` for ~10 ticks after each pad change. That is the "a page arrives
         * with its values, not without them" problem in miniature, and
         * warmCurrentPage already solves it: reported from the device as a
         * flash of `--` between pads.
         *
         * Bounded the same way as the entry warm -- it stops at the first
         * failed read -- so a module that has stopped answering costs one
         * timeout per pad change rather than a page of them.
         */
        warmCurrentPage();
    }

    /**
     * Adopt the instance the MODULE says is focused.
     *
     * Only for a level that declares `child_index_param` -- otherwise the
     * index is local UI state and there is nothing to read. Costs no stop of
     * its own; it rides on the preset-name stop.
     *
     * Deliberately NOT gated on a settle window. A settle means a KNOB is being
     * turned, and turning a knob does not change which pad you are editing;
     * playing one does. Gating this would mean the grid refused to follow the
     * pad you just hit for as long as your hand was on a knob, which is
     * precisely the moment it matters.
     */
    function syncChildIndexFromModule(p) {
        const name = p && p.level;
        const def = p && p.childLevel;
        if (!name || !def) return;
        const idxParam = childIndexParam(def);
        if (!idxParam) return;
        const raw = getParam(`${s.prefix}:${idxParam}`);
        const i = childIndexFromWire(def, raw);
        if (i === null) return;                 /* tri-state: not an answer */
        if (i === childIndexFor(name)) return;  /* already there */
        s.childIndex[name] = i;
        /* The module moved its own focus — a pad was hit, a preset loaded.
         * Whatever its mode is gated on may have moved with it, and unlike a
         * knob turn nothing on this grid wrote anything. See the gate stop. */
        if (s.conditionKeys && s.conditionKeys.size) s.gatesDue = true;
        dropChildLevelCache(name);
    }

    /*
     * `voicesOf(s.hierarchy)`, memoised against the hierarchy OBJECT.
     *
     * Identity is the right key: s.hierarchy is replaced wholesale by load()
     * and never mutated in place, so a new object IS a new contract, and a
     * fingerprint comparison would be more code for the same answer.
     */
    function voiceList() {
        if (s.voiceCacheFor !== s.hierarchy) {
            s.voiceCacheFor = s.hierarchy;
            s.voiceCache = s.hierarchy ? voicesOf(s.hierarchy) : [];
        }
        return s.voiceCache;
    }

    /**
     * The param a LIVE pad press is reported through, or null -- the first
     * child level declaring `child_press_param`, else the hierarchy's
     * `focus_press_param` (child_key.mjs / voices.mjs). Memoised against the
     * hierarchy OBJECT like voiceList: the host asks every tick to decide
     * whether the shim should be forwarding pads at all.
     *
     * Not scoped to the CURRENT page on purpose. The grid follows the module's
     * focus from any page (syncVoiceFromModule), so a hit while you are on the
     * reverb page should still land you on the drum you hit -- which is what
     * the module will do with the vouch. A level that declares it is the
     * module saying "tell me about presses"; the page you happen to be on is
     * not part of that request.
     */
    function livePressParam() {
        if (s.livePressCacheFor !== s.hierarchy) {
            s.livePressCacheFor = s.hierarchy;
            let k = null;
            const levels = (s.hierarchy && s.hierarchy.levels) || {};
            for (const name of Object.keys(levels)) {
                k = childPressParam(levels[name]);
                if (k) break;
            }
            s.livePressCache = k || focusPressParamOf(s.hierarchy);
        }
        return s.livePressCache;
    }

    /**
     * A FINGER hit a pad: say so. One write per press, note-on only -- the
     * value is the vouch itself, and WHICH pad is the module's to pair with the
     * note it receives (the pad-to-note map is Move's, not ours). Returns
     * whether anything was written, so the caller can leave the event to the
     * next handler when nothing asked for it.
     */
    function vouchLivePress() {
        const k = livePressParam();
        if (!k) return false;
        setParam(`${s.prefix}:${k}`, "1");
        /*
         * ⭑ A PAD PRESS IS THE EVENT A GATE IS MOST LIKELY WAITING FOR.
         *
         * A gate read on the ordinary rotation gets its turn once a pass — a
         * fifth of a second on a full page. That is fine for a refresh and
         * far too slow for "I hit a hat, show me the hat's pages", which is
         * the gesture the off-page gate exists to serve.
         *
         * This buys the latency back for nothing: it does not add a read, it
         * PRIORITISES one. The next stop is spent on a gate instead of on the
         * next knob value, so the answer lands in about a tick, and the knob
         * it displaced simply comes round next time. The rotation is a refresh
         * loop, not a sequence with meaning.
         */
        if (s.conditionKeys && s.conditionKeys.size) s.gatesDue = true;
        return true;
    }

    /**
     * Adopt the voice the MODULE says is focused — the SIBLING shape, and the
     * note fallback for a module that declares neither focus param.
     *
     * EXACTLY ONE INPUT IS LIVE PER MODULE, and the priority is the whole
     * point. The template shape is already served by syncChildIndexFromModule
     * above and is deliberately untouched here: `child_index_param` IS that
     * shape's focus input, so a module declaring it must never also be asked
     * for `last_note`. That is enforced by NOT ISSUING THE READ rather than by
     * ignoring the answer — two sources that are both consulted disagree the
     * moment the module moves its focus without a note (a preset load,
     * mrdrums' auto-select), and the disagreement LATCHES, because each source
     * keeps re-asserting itself on the next rotation.
     *
     * THE FOLLOW DOES NOT BRANCH ON `pad_layout`, and that is deliberate: it
     * follows whatever voices are declared, so a module that declares voices
     * before settling its layout still works. `padLayoutOf` IS imported now,
     * but only for the header minimap in padIconIndex — drawing a rack icon is
     * a claim about the surface and belongs to the layout; following a voice
     * is not. Do not add an `if (pad_layout !== "drums") return` here.
     *
     * Nothing here writes an LED or a MIDI byte. Move's firmware owns the pads;
     * this path is a read plus a navigation.
     *
     * Rides the same stop as syncChildIndexFromModule — so it costs the
     * rotation no stop of its own — and is likewise NOT gated on a settle
     * window. A settle means a KNOB is being turned, and turning a knob does
     * not change which pad you are editing; playing one does. Gating it would
     * mean the grid refused to follow the pad you just hit for as long as your
     * hand rested on a knob, which is precisely when it matters.
     *
     * IT IS AN EDGE, NOT A PIN — `s.voiceLatch`. The design says "HITTING a
     * pad navigates the grid to that voice's page", which is an EVENT, and
     * every one of the three inputs answers a STEADY STATE: `last_note` keeps
     * reporting the kick long after you stopped playing it. Acting on the
     * value rather than on its change re-navigated on every rotation stop, so
     * a jog detent was undone two ticks later and the user could not leave the
     * kick page at all — which on a 9W9 shape means Reverb, Delay and Main are
     * unreachable, and those are exactly the pages that shape has. It also
     * cost a warmCurrentPage() burst of IPC reads and made the screen reader
     * speak BOTH pages on every detent.
     *
     * Compare syncChildIndexFromModule directly above: it changes an INDEX in
     * place and never navigates, which is why running it on every stop is
     * harmless and why it needs no latch.
     *
     * The latch seeds to null and no resolved index is null, so the FIRST
     * answer after a component load still navigates — arriving on the focused
     * voice is right. A null (unresolved) read returns BEFORE the latch is
     * touched: clearing it would re-arm the yank on the next good read, so one
     * timeout would resurrect the whole defect.
     */
    /**
     * The header's pad minimap: which cell of Move's 4x4 drum rack is lit, or
     * null to draw nothing.
     *
     * PHYSICAL, not the list position — the note minus the rack base, so the
     * lit cell is where the pad sits under your hand. A map agreeing with the
     * page order instead would be a second bank bar, and there is already one
     * of those a row below.
     *
     * Gated on `pad_layout: "drums"` and NOT merely on "declares voices",
     * because this is the one thing in Schwung's own UI the layout declaration
     * drives: a chromatic module with per-zone notes is not a rack and must not
     * grow a rack icon. It is also why the field is declared rather than
     * inferred — see voices.mjs.
     *
     * Answers a NOTE, not a cell. Where note N sits on Move's rack is the
     * RENDERER's fact — it owns the rack's base and its bottom-left origin —
     * and computing a cell here would be a second copy of that geometry in a
     * file whose constants are pinned precisely to stop rects being redefined.
     * `-1` means "draw the empty box": we are on a rack but cannot place this
     * voice.
     *
     * IT FOLLOWS THE PAGE YOU ARE ON, not the voice the module last focused.
     *
     * Those coincide whenever the follow moved you — it moves you TO that
     * voice's page — but they part the moment you jog by hand, and then the
     * map is answering a question you did not ask: it showed the pad the
     * module thinks is focused while you were looking at a different drum.
     * Reported from the device. The map means "the pad this page edits", and
     * the page is the only thing that knows.
     *
     * That also makes the focused-voice bookkeeping redundant, so it is gone.
     * The token still drives the follow; nothing tracks a resolved index any
     * more, which removes the coupling that broke this once already (the latch
     * became a string and the icon was still indexing an array with it).
     *
     * A child level answers for its CURRENT instance, so a rack page lights
     * the pad you have selected within it. A page that is not a voice —
     * Reverb, My Presets, Module — lights nothing, because it edits no pad.
     *
     * Costs no read: the page and the child index are both already in hand.
     */
    function padIconNote() {
        if (!s.hierarchy || padLayoutOf(s.hierarchy) !== "drums") return null;
        const voices = voiceList();
        if (!voices.length) return null;
        const p = page();
        const lvl = p && p.level;
        if (!lvl) return -1;
        const ci = childIndexFor(lvl);
        for (const v of voices) {
            if (v.level !== lvl) continue;
            if (v.childIndex === null || v.childIndex === ci) return v.note;
        }
        return -1;                    /* this page edits no pad */
    }

    function syncVoiceFromModule() {
        const hier = s.hierarchy;
        if (!hier) return;
        /* The hierarchy is already in hand — re-reading `ui_hierarchy` here
         * would cost a stop AND could answer a different tri-state than the
         * page set was planned from. Memoised against the hierarchy OBJECT,
         * which is stable for the plan's lifetime: this runs on every rotation
         * stop, and mrdrums' 16 voices were 16 objects allocated and thrown
         * away each time, most stops discarding them at the very next line. */
        const voices = voiceList();
        if (!voices.length) return;             /* opted out: costs nothing */

        /*
         * The template shape owns its focus. Nothing to do, and above all
         * nothing to READ — see the priority note above.
         *
         * Scoped to the levels that actually CONTRIBUTE VOICES. Scanning every
         * level in the file made one unrelated child level — an 8-instance LFO
         * bank that happens to declare `child_index_param` — silently disable
         * the follow for the whole module, sibling drum voices and all. The
         * priority rule is about the level that owns the VOICES; a focus param
         * on some other level is not a competing source for this one.
         */
        const levels = hier.levels || {};
        for (const v of voices) {
            if (childIndexParam(levels[v.level])) return;
        }

        /*
         * THE MODULE OWNS THE FOCUS, AND NOTHING INFERS IT FROM WHAT IS PLAYED.
         *
         * There used to be a third input here: `synth:last_note`, the note the
         * chain host last saw reach the synth. It is deleted, and the reason is
         * decisive — A SEQUENCER PLAYS NOTES. With a pattern running, every hit
         * is a note, so the grid would change page on every drum in the bar and
         * the editor would be unusable exactly when you are listening to what
         * you edited. "The pad you HIT" is a human gesture; "the note that
         * SOUNDED" is not the same fact and cannot stand in for it.
         *
         * Nor can the two be told apart where it mattered. A pad press and a
         * clip playing both arrive at the synth through Move's MIDI_OUT echo,
         * tagged the same. Cable 0 does carry real presses — the shim routes
         * them to the focused slot as MOVE_MIDI_SOURCE_INTERNAL — but only for
         * a module that declares CAPTURE RULES, and a module able to do that is
         * equally able to publish a focus param. The fallback bought nothing
         * its own precondition did not already provide.
         *
         * 9W9 is the proof by construction: its `seq_voice` is written only by
         * `set_param` from the UI and never inferred from MIDI, in a drum
         * module with eleven voices and a note map of its own.
         *
         * `synth:last_note` still exists and is still served — it is a useful
         * thing for a sequencer to ask — but NOTHING NAVIGATES ON IT.
         */
        const focusParam = focusParamOf(hier);
        if (!focusParam) return;
        const raw = getParam(`${s.prefix}:${focusParam}`);
        /* "<count>:<level>" or a bare value — see focusToken. The COUNT is what
         * makes re-hitting the pad you are already latched on work. */
        const { token, value } = focusToken(raw);
        /* A level NAME first — that is what the declaration documents — and a
         * numeric voice index second, because a module may answer either and
         * both are unambiguous. Both refuse a failed read. */
        let vi = voiceIndexFromLevel(voices, value);
        if (vi === null) vi = voiceIndexFromWire(voices, value);
        /*
         * TRI-STATE. null is "no information", never voice 0. Adopting the
         * first voice because a read timed out would move the user off the
         * pad they were editing, re-keying every page on screen and dropping
         * its cached values — the same cost the child-index path refuses.
         *
         * Before the latch, so a failed read leaves the latch alone.
         */
        if (vi === null) return;

        /*
         * THE EDGE. A repeat of the answer we last acted on does nothing at
         * all — no navigation, no warm, no announce.
         *
         * Latched on the TOKEN, not on the resolved voice. Where a module
         * answers "<count>:<level>" the token carries the hit count, so
         * hitting the SAME pad again is a new event and navigates; latching on
         * the voice index made that a no-op, and the user who hit the kick,
         * browsed to Reverb and hit the kick again stayed on Reverb. 9W9 has
         * published a counter for exactly this reason since before the
         * contract existed. A module answering a bare value latches on the
         * value, which is the old behaviour exactly.
         */
        if (token === s.voiceLatch) return;
        /* Latched on the ANSWER, not on the outcome: a voice we cannot route
         * to below is still an answer we have dealt with, and re-deciding it
         * every stop is the same waste. */
        s.voiceLatch = token;

        const v = voices[vi];
        if (!v || !v.level) return;

        if (v.childIndex !== null) {
            /*
             * A rack contributed by a CHILD level whose level names no
             * `child_index_param` — examples/voice-poc's own `pads` level is
             * exactly this shape (`child_note_base: 60`, no focus param), and
             * the old bail discarded it, so the shipped example advertised a
             * shape the feature structurally could not reach.
             *
             * Nothing else owns the focus here, so adopt it locally the way a
             * pick from the instance list does — the index re-keys the level's
             * pages, and the cached values belonged to the previous instance.
             * A level that DOES declare child_index_param never gets here (we
             * returned above); syncChildIndexFromModule stays its single owner.
             */
            if (childIndexFor(v.level) !== v.childIndex) {
                s.childIndex[v.level] = v.childIndex;
                dropChildLevelCache(v.level);
            }
        }

        const cur = page();
        if (cur && cur.level === v.level) return;   /* already there */
        const target = s.pages.findIndex(
            (q) => q && q.level === v.level && q.kind === PAGE_KNOBS);
        if (target < 0) return;                 /* a voice with no grid page */
        /* `remember: false`: the module named a voice, so land on that voice's
         * page rather than on whatever page of that section was last visited. */
        goToPage(target, { remember: false });
    }

    function neighbourPrefetch(cur) {
        if (s.tickCount < (s.prefetchHoldUntil || 0)) return null;
        for (const k in s.settleUntil) {
            if ((s.settleUntil[k] || 0) > s.tickCount) return null;
        }
        for (const d of [1, -1]) {
            const q = s.pages[s.pageIndex + d];
            if (!q || q.kind !== PAGE_KNOBS || !Array.isArray(q.keys)) continue;
            for (const k of q.keys) {
                if (!k) continue;
                if (cur.keys.indexOf(k) >= 0) continue;
                if (!(k in s.values)) return { key: k, page: q };
            }
        }
        return null;
    }

    function tick() {
        s.tickCount++;
        flushDueWrites();
        judgePendingRefusal();
        /* After flushDueWrites, which is itself a writer of condition keys, so
         * its changes fold into the same single plan. Before everything below,
         * which reads s.pages.
         *
         * Same-frame holds for WRITES only. The read cursor and acceptValue —
         * the other caller of replanIfCondition, for a gate the module, an LFO
         * or a recall moved underneath the grid — run later in this same tick,
         * so a read-driven reveal lands on the NEXT frame (~23 ms), not this
         * one. Cheap and correct in that order; moving this below the cursor
         * to buy the frame back would put a plan after the guards that read
         * s.pages. */
        flushReplan();
        expireTurnClaim();
        serviceEditGesture();

        /*
         * Re-try an unresolved contract BEFORE the page guards below: an
         * unresolved first load leaves no page at all, so anything hung off the
         * read cursor would never run and the grid would stay blank forever.
         */
        let triedReresolve = false;
        if (s.contractUnresolved && s.tickCount % CONTRACT_RETRY_INTERVAL_TICKS === 0) {
            triedReresolve = true;
            maybeReresolveContract(() => reloadIfChanged(s.lastLoadOpts));
        } else if (s.contractGaveUp && s.tickCount % CONTRACT_RECOVER_INTERVAL_TICKS === 0) {
            /* The budget is spent and the screen is released, but keep
             * looking: whatever was blocking the channel (a module loading a
             * bank on the audio thread) ends eventually, and the user should
             * not have to navigate away and back to find out. Costs one read
             * per interval, and only while the component is unreadable. */
            triedReresolve = true;
            reloadIfChanged(s.lastLoadOpts);
            if (s.contractUnresolved) {
                /*
                 * Still refusing. Put it straight back to given-up.
                 *
                 * A failed reload sets contractUnresolved and, because the
                 * flag had been cleared, hands out a FRESH retry budget — so
                 * without this the slow probe re-arms the fast loop every
                 * time, and "one read every ten seconds" becomes a permanent
                 * 30-tick retry cycle that also re-holds the screen. Caught by
                 * the read-count assertion in test_contract_recovery.sh, which
                 * is why that test counts reads and not just outcomes.
                 */
                s.contractUnresolved = false;
                s.contractGaveUp = true;
            }
        }

        /*
         * The settle runs BEFORE the page-kind guards below, because the
         * selection that made the contract stale is made ON the preset or
         * items page and those return early. Waiting until the user reached a
         * knob page would mean the read never happened while browsing, which
         * is precisely when the labels are wrong.
         */
        if (!triedReresolve) {
            triedReresolve = maybeSettleContract(() => reloadIfChanged(s.lastLoadOpts));
        }

        const p = page();
        /*
         * A MODULE-DRAWN BROWSER ticks BOTH lanes.
         *
         * An ordinary preset page has no knobs, so the preset lane is all there
         * is and returning here is right. One that carries knobs must also run
         * the value lane below, or its picture is drawn from values nobody ever
         * fetched -- which showed as a face page reading the vowel it happened
         * to inherit from a neighbouring page rather than the live one.
         *
         * Two reads per tick on that page instead of one. That is the cost of a
         * screen that is a browser and a knob page at once, and it is bounded:
         * only this page, only while it is up.
         */
        if (p && p.kind === PAGE_PRESET) { tickPreset(p); if (!p.canvas) return null; }
        if (p && p.kind === PAGE_ITEMS) { tickItems(p); return null; }
        /* Reads AND live values: a custom browser page carrying knobs needs
         * both, or its picture is drawn from values nobody ever fetched. */
        /*
         * A module-drawn page with NO knobs still reads its declared extra_keys.
         *
         * Without this a canvas page could only stay live by borrowing a knob:
         * dr32's Resample page carries Master's knob for no other reason, and a
         * level's knob grid is always planned BEFORE its canvas page -- so a
         * module that wants its canvas to be the page you land on (Radio
         * Garden's browser) could not have both. The rotation already copes
         * with an empty key list: every key-indexed lane is guarded on
         * p.keys.length, and the stops degrade to the preset-name stop plus
         * the extras.
         */
        if (!pageHasKnobs(p) && !canvasHasExtraKeys(p)) return null;

        refreshModulatedValues(p);
        /* Before anything spends this tick's stop: which step is under the
         * finger decides whether the held lane below runs at all, and it is a
         * free SHM byte rather than a read. */
        syncHeldStep(p);

        /* One extra stop in the rotation reads the preset name, which a
         * hardware synth would put in its display and which no module declares
         * as a param. */
        /*
         * ...and one stop per viz EXTRA KEY: a value the picture needs that is
         * not on the page, so the ordinary per-key rotation never asks for it.
         * granny is the case — `sample_path` is on no knobs list, so the sample
         * cell had no filename to decode and drew a synthetic waveform for a
         * sample that was never loaded.
         *
         * Bounded by construction: only detectSample sets extraKeys, only when
         * the file is off-page, and only ever one of them. It is a stop in the
         * rotation, not a read per frame — the same bargain the preset name
         * takes.
         */
        const extraKeys = vizEnabled ? vizExtraKeys() : [];
        /* A module-drawn page can depend on read-only state that is not one of
         * its encoder keys (animation snapshots are the motivating case).
         * Read it on this same bounded rotation; never synchronously in draw. */
        if (p.canvas && Array.isArray(p.canvas.extraKeys)) {
            for (const k of p.canvas.extraKeys) {
                if (!k || extraKeys.indexOf(k) >= 0) continue;
                /* A key that already has a cell on this page is already in the
                 * rotation. Declaring it here as well would buy nothing and
                 * cost a second stop reading the same value -- the planner
                 * cannot rule it out, because the canvas travels to the preset
                 * browser too and the two pages carry different key lists. */
                if (p.keys.indexOf(k) >= 0) continue;
                extraKeys.push(k);
            }
        }
        /*
         * A GATE KEY IS READ WHEN SOMETHING OUTSIDE THE GRID MOVED.
         *
         * `visible_if` hides a level or a cell whose condition is false, and
         * the re-plan that brings it back is driven by the condition's value
         * CHANGING -- which the controller only notices for keys it reads.
         *
         * ⚠ IT IS AN EVENT, NOT A POLL, and that distinction is the whole
         * design. A gate whose value only ever changes BECAUSE OF A WRITE
         * FROM THIS GRID already re-plans: the write path calls
         * replanIfCondition, and the planner's evaluator reads whatever else
         * it needs on demand. echidna-fx is built that way -- 18 derived
         * flags per slot, all downstream of one Cat knob that IS a cell --
         * and polling its ~72 condition keys would spend four stops a page
         * refreshing values that were already correct, slowing the knobs it
         * shares the rotation with for nothing.
         *
         * What has no path today is a gate that moves with NO grid
         * interaction at all: a module whose mode lives outside the grid,
         * where the pad you hit selects the voice and two voice types want
         * different pages. So the gates are marked due exactly when the grid
         * learns of such a move -- a live pad press (vouchLivePress) or the
         * module's own focus changing (syncChildIndexFromModule) -- and are
         * read one per tick from the next stop. Idle, this costs nothing at
         * all.
         *
         * `conditionKeys` comes from the planner's pre-pass over EVERY level,
         * including hidden ones, so a level that is off can come back on.
         */
        if (s.gatesDue) {
            const due = [];
            for (const k of s.conditionKeys) {
                if (!k || p.keys.indexOf(k) >= 0) continue;   /* a cell is read anyway */
                if (gateWireKey(k) === null) continue;        /* ambiguous: evaluator reads it */
                due.push(k);
                if (due.length >= MAX_DECLARED_EXTRA_KEYS) break;
            }
            const k = due[s.gateAt || 0];
            if (!k) { s.gatesDue = false; s.gateAt = 0; }
            else {
                s.gateAt = (s.gateAt || 0) + 1;
                if (s.gateAt >= due.length) { s.gatesDue = false; s.gateAt = 0; }
                const gv = getParam(gateWireKey(k));
                const before = s.values[k];
                /* "" is a MISS for anything but an opaque key -- the chain
                 * host's answer for a key nobody serves (acceptValue's rule).
                 * Storing it is how a wrongly resolved gate used to become a
                 * cached verdict the evaluator then trusted for good; a miss
                 * leaves the evaluator to read the key itself. */
                const meta = s.metaIndex ? s.metaIndex.getOrGuess(k) : null;
                const miss = gv === "" && !(meta && meta.kind === KIND_OPAQUE);
                if (miss) delete s.values[k];
                else if (gv !== null && gv !== undefined) s.values[k] = gv;
                if (s.values[k] !== before) replanIfCondition(k);
                return null;
            }
        }

        /*
         * THE NEIGHBOUR LANE — why the incoming page arrives populated.
         *
         * The rotation serves one key per tick, so a page of 8 knobs takes ~9
         * ticks (~200ms) to fill. Jog to it and you watch it populate a cell at
         * a time. This spends a stop on a key belonging to page ±1 that is not
         * yet cached, so by the time you arrive it is already there.
         *
         * It PAIRS with observeLanded rather than replacing it. This stops the
         * cells arriving one by one; that stops what arrives from animating.
         * Neither covers the other: a warm page still has to not animate in
         * (the lane cannot reach a component`s FIRST page — nothing is adjacent
         * to a page set that does not exist yet), and a page that does not
         * animate still fills in slowly without this.
         *
         * Bounded by construction: only UNCACHED keys, only the two adjacent
         * pages, so it goes quiet on its own and stays quiet. A lane that kept
         * reading would cost ~2.8ms per tick — more than the 1.68ms whole-page
         * render it decorates — which is why the test counts reads rather than
         * checking that the values are present. "The values are there" passes
         * just as well with a lane that never stops.
         *
         * The stop is CONDITIONAL, so a warm neighbourhood costs nothing at
         * all. That makes `stops` change by one as the lane opens and closes,
         * which shifts `at` by one for a tick. Harmless: the rotation is a
         * refresh loop, not a sequence with meaning — a key merely gets its
         * turn one tick early or late.
         *
         * Blocking at jog time was rejected: up to eight uncached keys is
         * ~22ms of dead time on a page's first visit, a visible hitch on the
         * exact gesture this exists to smooth.
         */
        const warm = neighbourPrefetch(p);
        const stops = p.keys.length + 1 + extraKeys.length + (warm ? 1 : 0);
        const at = s.cursor % stops;
        s.cursor = (s.cursor + 1) % stops;

        if (warm && at === stops - 1) {
            /* fullKey resolves a CHILD-level template against the page the key
             * belongs to, so the neighbour page is passed explicitly — the
             * default is the CURRENT page, which would ask the wire about
             * `synth:p3` when the neighbour serves `synth:part2_p3`. */
            const v = getParam(fullKey(warm.key, warm.page));
            /* The tri-state, same as everywhere: a read that did not complete
             * must not be cached as a value, and neither must the "" a served
             * channel returns for a key nobody answers. Leaving it absent
             * simply means the lane tries it again — and nothing revisits a
             * key that IS in s.values, so caching either would blank that cell
             * for good. */
            if (v !== null && v !== undefined && v !== "") s.values[warm.key] = v;
            return null;
        }

        /* Give late metadata a chance to arrive, on a wall-clock cadence. */
        if (!triedReresolve && s.tickCount % META_RETRY_INTERVAL_TICKS === 0) {
            maybeResettle(() => reloadIfChanged(s.lastLoadOpts));
        }

        /* AFTER the metadata retry, deliberately. The probe RETURNS, so ahead
         * of it it could eat a retry tick outright whenever the two cadences
         * coincided -- which they do every 1032 ticks, and that was enough to
         * leave osirus's `(loading)` enum placeholder up for good in the one
         * test that waits for it. A lane that takes a turn must never be able
         * to starve one that fires on a schedule. */
        /*
         * HOLD A STEP AND SEE WHAT IS LOCKED ON IT.
         *
         * The read half of the p-lock gesture. Writing one has worked for a
         * while -- hold a step, turn a knob, the value is stored on that step
         * -- and nothing on the screen ever said so, which is what made a
         * working feature read as a missing one: you set values you could
         * never see again.
         *
         * `<key>:held` is answered by the shim, which knows the held step and
         * owns the step->phase arithmetic; the chain evaluates its lane at
         * that phase. Empty is every kind of "no" -- no step, two steps, a
         * step the strip cannot place, no lane, nothing at that phase -- and
         * none of them is the value 0, which is why this never writes a
         * decoration for an empty answer. A knob reading someone else`s number
         * because a step went down would be worse than showing nothing.
         *
         * It SPENDS A STOP, like the modulation probe: the page fills in over
         * one rotation (~130 ms for eight knobs), and the budget stays one
         * read per tick. Ahead of the probe because it is the transient of the
         * two -- the finger is on the button now.
         */
        /* THE HELD READOUT WAITS FOR THE HOLD, exactly as the lock map does.
         *
         * Both are the same gesture's presentation and they were appearing at
         * different moments: the values on the PRESS, the map half a second
         * later. Reported from the device -- "we show the knob value before
         * the map comes in, it should appear when the map is there".
         *
         * It also completes the other half of the point: with this gated too,
         * a TAP does no IPC at all. This read is one param per tick while a
         * step is down, and a tap was paying it for nothing.
         *
         * THE WRITE PATH IS NOT GATED and must not be: a p-lock has to work
         * faster than the tap threshold (hold a step, turn a knob, done inside
         * 100 ms), and it seeds `heldValues` itself when it writes, so the
         * pending-flush that turns a late detent into a lock still finds it. */
        if (s.heldStep >= 0 && p.keys.length &&
            !(io.heldStepIsHold && !io.heldStepIsHold())) {
            const key = p.keys[s.heldCursor % p.keys.length];
            s.heldCursor = (s.heldCursor + 1) % p.keys.length;
            if (key) {
                const a = getParam(fullKey(key) + ":held");
                if (a === null || a === undefined || a === "") {
                    delete s.heldValues[key];
                } else {
                    /* "<value> <exact>" -- `exact` says a point SITS on this
                     * step rather than the curve passing through it. Both are
                     * shown; only an exact one is what a turn would replace,
                     * which is the distinction a lock mark has to carry or it
                     * invites editing a point that is not there. */
                    const sp = a.lastIndexOf(" ");
                    const v = sp > 0 ? a.slice(0, sp) : a;
                    const exact = sp > 0 && a.slice(sp + 1) === "1";
                    s.heldValues[key] = { value: v, exact };
                }
                applyHeldDecorations(p);
            }
            return null;
        }

        /*
         * THE MODULATION PROBE, for a consumer that injects no predicate.
         *
         * `isModulated` is host state, so the library used to default to a
         * flat "no" -- and a module that binds this controller from its own
         * `ui_chain.js` (9W9) supplies getParam/setParam/announce and nothing
         * else. Its `modCache` stayed empty, `refreshModulatedValues` had
         * nothing to read, and the knob showed the BASE while an LFO or an
         * automation lane drove the parameter underneath it. Not an error and
         * not a missing page: the knob simply never moved, which reads as
         * "automation isn't playing".
         *
         * IT SPENDS A STOP, it does not add a read. The cursor's budget is ONE
         * read per tick and that is a frame-rate fact (an IPC round trip is
         * ~2.8 ms against a 1.68 ms whole-page render), so probing alongside
         * the value would have doubled it for exactly the consumers that own
         * their own screen. One stop in MOD_PROBE_EVERY goes to the flag
         * instead of to a value; a page is fully probed within
         * keys * MOD_PROBE_EVERY ticks (~0.8 s for eight knobs at 60 Hz),
         * which is the right timescale -- modulation starts and stops when a
         * routing is edited or playback reaches a lane, never per frame.
         *
         * The host injects its own predicate and never reaches this: its reads
         * happen inside the io, outside this budget, and it carries a
         * base-vs-live fallback for targets that do not serve `:modulated`.
         */
        if (!isModulated && p.keys.length &&
            s.tickCount % MOD_PROBE_EVERY === 0) {
            const key = p.keys[s.modProbeCursor % p.keys.length];
            s.modProbeCursor = (s.modProbeCursor + 1) % p.keys.length;
            if (key) {
                const m = getParam(fullKey(key) + ":modulated");
                /* Tri-state as everywhere: "" is a channel that does not serve
                 * the key (no modulation system behind this consumer) and null
                 * is a read that did not complete. Neither is "not modulated
                 * any more", so neither clears a flag. */
                if (m === "1") s.modCache[key] = true;
                else if (m === "0") s.modCache[key] = false;
            }
            return null;
        }


        if (at === p.keys.length) {
            const pn = getParam(`${s.prefix}:preset_name`);
            s.presetName = (pn && pn.length) ? pn : null;
            /*
             * ...and, on the same stop, which instance the MODULE says is
             * focused. Folded in here rather than given a stop of its own so a
             * child level costs the rotation nothing extra -- the same bargain
             * the preset name takes, and the reason both live on one stop.
             *
             * A NULL answer changes nothing. childIndexFromWire refuses a
             * failed read, an empty one, a non-number and an out-of-range
             * index, and adopting 0 from any of those would silently move the
             * user off the instance they were editing -- re-keying every page
             * and dropping its cached values -- because a read timed out.
             */
            syncChildIndexFromModule(p);
            /* ...and, on the SAME stop, the sibling/note shapes. One of the
             * two runs for any given module and never both — see the priority
             * note on syncVoiceFromModule. */
            syncVoiceFromModule();
            return null;
        }
        if (at > p.keys.length) {
            /* A plain read: an extra key is a filename, never modulated and
             * never turned, so it skips the modulation and settle lanes.
             *
             * The tri-state applies, and it has THREE branches — which is the
             * bug this used to have. It dropped `""` along with null, on the
             * reasoning that a failed read must not become "no sample". True
             * of null; false of `""`, which is the channel saying there IS no
             * file. Dropping it left `s.values[key]` UNDEFINED forever, and
             * undefined is indistinguishable from null downstream:
             *
             *   - the cell renders "--" (read did not answer) where it should
             *     read NONE (there is no file). Reported from the device as
             *     "why does granny show -- instead of none" — and the log
             *     settles it: across 41MB, `sample_path` never once appears in
             *     a param_giveup, so the read was succeeding the whole time.
             *   - the empty-file graphic suppression in render_page_movy keys
             *     on `=== ""`, so on granny's ROOT page — where the file is
             *     off-page and therefore an extra key — an empty sample still
             *     drew the empty waveform this was supposed to remove.
             *
             * So: store an empty answer, drop only a missing one. */
            const ek = extraKeys[at - p.keys.length - 1];
            if (!ek) return null;
            const ev = getParam(fullKey(ek));
            const was = s.values[ek];
            if (ev !== null && ev !== undefined) s.values[ek] = ev;
            /* This lane stores straight into s.values rather than going
             * through acceptValue -- see the tri-state note above, which is
             * deliberately different here. So the condition re-plan, which
             * acceptValue would otherwise have fired, is made explicitly. A
             * gate read on this lane is the whole reason a level hidden by
             * `visible_if` can ever come back. */
            if (s.values[ek] !== was) replanIfCondition(ek);
            return null;
        }
        const key = p.keys[at];
        if (!key) return null;

        /* Do not clobber a value the user is actively turning — nor one
         * still waiting for its release (`commit: "release"`), which the
         * device has not been told yet and would read back as the old one. */
        if ((s.settleUntil[key] || 0) > s.tickCount) return null;
        if (s.pendingWrite[key] !== undefined) return null;

        /* Refresh this key's modulation flag on the SAME rotation as its value.
         *
         * The renderer asks `modulated(key)` for every cell of every draw, and
         * each of those was a synchronous round trip: measured on device, the
         * `<key>:modulated` reads were 3.5 of the grid's 7.1 reads per tick —
         * half of them — for an indicator that only changes when the user
         * edits a modulation routing. (Worse on a full page: eight knobs is
         * eight round trips per draw, and the no-`:modulated` fallback path
         * costs up to three reads each.)
         *
         * On the cursor it costs one read per tick and the whole page is
         * current within `stops` ticks — under 0.2s, for a tick mark. */
        /*
         * A MODULE MAY DECLARE A PARAM LIVE, and that is not the same question
         * as "is something routed to it".
         *
         * `isModulated` asks the chain's modulation system, which knows about
         * LFOs and macros. It cannot know that a synth drives its own vowel
         * from pad pressure, or that a value moves for any other reason inside
         * the module -- so a picture of that value sat frozen at whatever the
         * knob last said while the sound changed underneath it.
         *
         * `"live": true` on the param says so. It costs what any modulated key
         * costs: the effective value is refreshed EVERY TICK
         * (refreshModulatedValues, MOD_FAST_READS_PER_TICK) rather than waiting
         * for the value rotation, which is the whole point -- a rotation stop
         * on an eight-knob page lands about four times a second, and an
         * animation drawn from that is a slideshow.
         */
        const _lm = s.metaIndex ? s.metaIndex.getOrGuess(key) : null;
        /* With no injected predicate the flag comes from the PROBE lane below,
         * which spends a rotation stop rather than adding a read -- so leave
         * whatever it last found rather than clearing it here. */
        if (isModulated) s.modCache[key] = !!isModulated(fullKey(key));
        if (_lm && _lm.live === true) s.modCache[key] = true;
        if (isAutomated) s.autoCache[key] = !!isAutomated(fullKey(key));

        /* The pointer wants the base — what the user set — so ask for it
         * directly. (Since #276 the plain key also answers with the base for
         * a modulated target, but `:base` is the explicit ask and works
         * against any chain host.) The driven value belongs to the dot,
         * which reads `:effective` in refreshModulatedValues.
         *
         * `:base` is served by chain_mod_get_base_for_subkey and only exists
         * while a target is active, so fall back rather than blank the knob if
         * the flag and the target ever disagree. */
        /*
         * ...EXCEPT WHILE A SCENE SNAPSHOT IS ARMED FOR EDITING (#738).
         *
         * Armed, a turn edits the SNAPSHOT, not the knob: the chain stores it
         * as a lock (chain_scene_edit_write) and leaves the base alone. So
         * `:base` answers the knob as it was BEFORE the edit -- and the cell,
         * read back ~200 ms after the hand stops, snapped to that old value,
         * and the next turn stepped FROM it (onKnobTurn steps from the cached
         * value), writing a lock computed from the wrong start back over the
         * one just made. Audio was right the whole time; only the picture and
         * the next turn were wrong.
         *
         * The plain key already answers what a turn changes while armed: the
         * snapshot's lock when this param is locked in it
         * (chain_scene_edit_read), the knob otherwise -- the contract
         * saveChainConfigToDir's comment in shadow_ui.js states. So armed, ask
         * it directly. The save paths keep reading `:base`, which is right
         * for them: they persist the knob, not the lock.
         */
        let raw = null;
        if (moving(key) && !sceneArmedOf()) raw = getParam(fullKey(key) + ":base");
        /*
         * "" counts as a MISS, not as a value.
         *
         * A key nobody serves does not answer null — the shim replies with an
         * error and a zeroed buffer, and the JS binding hands back "". So an
         * empty `:base` sailed through this fallback as a legitimate reading,
         * the plain key was never asked, and the cell showed Number("") = 0.
         *
         * On the slot-settings grid that was the visible bug: turn Volume, let
         * go, and ~200ms later — when the settle window expires and the cursor
         * reads again — it dropped to 0%. Volume was never 0; the value the UI
         * held was an empty string. Both halves of the fallback take the same
         * view, so a module that answers "" for a real key is also not
         * mistaken for one that answered zero.
         */
        if (raw === null || raw === undefined || raw === "") raw = getParam(fullKey(key));

        const meta = s.metaIndex.getOrGuess(key);
        /*
         * ...and for an OPAQUE key, "" is a VALUE.
         *
         * The miss rule above is right for a number and wrong for a filepath.
         * An empty filepath is the module saying there is no file — the exact
         * thing NONE exists to report — and discarding it left
         * `s.values[key]` undefined forever, which renders "--".
         *
         * THE REPRO NAMED IT. "It showed none, I clicked into it, went back
         * and it showed --", on granny, permanently. Every piece fits only
         * this:
         *
         *   - granny declares sample_path in `main.params` but not in
         *     `main.knobs`, so on the ROOT page it is OFF-page and arrives
         *     through the viz extra-key stop, which does store "". That read
         *     is what put NONE on the screen, and `s.values` accumulates
         *     across pages, so it survived the jog to "Main - 2".
         *   - returning from the filepath browser REBUILDS the controller
         *     (a fresh io object per componentParamPagesIo call), emptying
         *     `s.values`.
         *   - on "Main - 2" the file IS a page key, so it comes through THIS
         *     path — which threw the answer away every rotation. The root
         *     page's extra-key stop never runs while you are on Main - 2, so
         *     nothing ever refilled it.
         *
         * And it is invisible in the log: the read SUCCEEDS every time, so
         * `sample_path` never appears in a param_giveup — across 41MB it never
         * once does. A value being discarded looks exactly like a value being
         * read.
         *
         * Scoped to KIND_OPAQUE. For a number or an enum an empty answer is
         * still a miss, which is what keeps the slot-settings Volume bug
         * fixed: "" sailing through as a reading showed Number("") = 0.
         */
        if (!acceptValue(key, raw, meta)) return null;
        return key;
    }

    /* ------------------------------------------------------------- input */

    /**
     * Open the page picker: one entry per section rather than per page, since a
     * list of 76 pages is the same chore in a different shape. minijv folds to
     * under 25 entries this way.
     */
    /* ------------------------------------------------------------- menu */


    /* ------------------------------------------------------------ items */

    function itemsState(p) {
        const pg = p || page();
        if (!pg || pg.kind !== PAGE_ITEMS) return null;
        let st = s.items[pg.name];
        if (!st) st = s.items[pg.name] = { list: [], cursor: 0, current: -1, read: 0 };
        /*
         * A DERIVED list is built HERE, not in tickItems, because it needs no
         * read and therefore must not depend on tick order. Built there, a
         * click that arrived before the first tick found an empty list and
         * enterMenu refused it -- the selector looked dead until a frame had
         * passed.
         *
         * The level declares how many children and what to call them, so this
         * is arithmetic, not I/O.
         */
        if (Array.isArray(pg.derivedLabels)) {
            const n = pg.derivedLabels.length;
            if (st.list.length !== n) {
                st.list = pg.derivedLabels.map((label, i) => ({ index: i, label }));
                if (st.cursor >= n) st.cursor = Math.max(0, n - 1);
            }
            /* A child selector knows its own answer; a mode selector is told
             * by the module, so its `current` comes from the tick read. */
            if (pg.childOf) st.current = childIndexFor(pg.childOf);
        }
        return st;
    }

    /**
     * Two reads, alternating: the list itself and the current selection.
     *
     * The list is re-read rather than fetched once because it is runtime data —
     * a soundfont appears when the user copies one onto the device — but on the
     * same one-per-tick budget as everything else on this screen.
     */
    function tickItems(p) {
        const st = itemsState(p);
        if (!st) return;
        /*
         * A DERIVED list costs no IPC. The level declares how many children
         * and what to call them, so there is nothing to read and nothing that
         * can go stale -- and `current` comes from local state rather than
         * from a module param.
         */
        /*
         * The LIST is already built and cannot go stale. A child selector has
         * nothing else to ask for either -- the selection is ours. A MODE is
         * the module's state, so its current value is still read, on the same
         * one-per-tick budget.
         */
        if (Array.isArray(p.derivedLabels)) {
            if (!p.selectParam || p.childOf) return;
            const raw = getParam(fullKey(p.selectParam));
            if (raw === null || raw === undefined) return;   /* failed read: not news */
            const at = p.derivedLabels.findIndex(
                (l) => String(l).toLowerCase() === String(raw).trim().toLowerCase());
            /* The module answers "Performance" where the hierarchy says
             * "performance", so the match is case-insensitive. A numeric
             * answer is an index. */
            if (at >= 0) st.current = at;
            else {
                const n = parseInt(raw, 10);
                if (isFinite(n) && n >= 0 && n < st.list.length) st.current = n;
            }
            return;
        }
        const at = st.read % 2;
        st.read++;
        if (at === 0) {
            const parsed = parse(getParam(fullKey(p.itemsParam)));
            if (Array.isArray(parsed)) {
                st.list = parsed.map((it, i) => ({
                    index: (it && it.index !== undefined) ? it.index : i,
                    label: String((it && (it.label || it.name)) || `Item ${i + 1}`),
                }));
                if (st.cursor >= st.list.length) st.cursor = Math.max(0, st.list.length - 1);
            }
        } else if (p.selectParam) {
            const n = parseInt(getParam(fullKey(p.selectParam)), 10);
            if (isFinite(n)) st.current = n;
        }
    }

    /** Move the highlight. No device write — choosing is the click. */
    function stepItems(delta) {
        const st = itemsState();
        if (!st || !st.list.length) return false;
        const before = st.cursor;
        st.cursor = Math.max(0, Math.min(st.list.length - 1, st.cursor + delta));
        if (st.cursor === before) return false;
        const it = st.list[st.cursor];
        announce(`${it.label}, ${st.cursor + 1} of ${st.list.length}`);
        return true;
    }

    /**
     * Commit the highlighted item and leave.
     *
     * Where to leave TO is the declaration's business: a level with navigate_to
     * is saying "having chosen, you want to be here". Without one, the first
     * grid page, same as the preset browser. A named level that plans both a
     * preset browser and a grid means the browser — see below.
     */
    function commitItem() {
        const p = page();
        const st = itemsState(p);
        if (!st || !st.list.length) return false;
        const it = st.list[st.cursor];
        if (p.modeSelect) {
            /*
             * A mode RE-ROOTS the hierarchy: the level named by the mode
             * becomes the walk root, so every page after this one is a
             * different page. The param write below tells the module; this
             * tells the planner, and re-plans from the cached contract so the
             * new pages are there before the next frame.
             *
             * armContractSettle further down books a re-read as well, because
             * the module may republish once it has switched -- minijv resets
             * its emulator to change mode, which is not instant.
             */
            const chosen = (p.derivedLabels || [])[it.index];
            if (chosen !== undefined) {
                if (s.lastLoadOpts) s.lastLoadOpts.mode = chosen;
                else s.lastLoadOpts = { mode: chosen };
            }
        }
        if (p.childOf) {
            /*
             * A child is chosen LOCALLY -- there is no param to write. It
             * re-keys the level's own pages, so the same `partlevel` cell now
             * addresses a different part, and every value cached for that
             * level belonged to the previous one. Dropping them is what stops
             * the old part's numbers sitting under the new part's labels.
             */
            s.childIndex[p.childOf] = it.index;
            /*
             * ...and tell the MODULE, when it owns the focus. The param is the
             * single source of truth in both directions, so a pick is the same
             * write the module itself would make -- which is what stops a user
             * choosing from this list and a module auto-following the pad you
             * played from ever disagreeing.
             *
             * Written through the level, NOT through childResolve: this key
             * names the level, not an instance of it, so resolving it would ask
             * for `p01_focused_pad`.
             */
            const idxParam = childIndexParam(childLevelDef(p.childOf));
            if (idxParam) {
                setParam(`${s.prefix}:${idxParam}`,
                         childIndexToWire(childLevelDef(p.childOf), it.index));
            }
            dropChildLevelCache(p.childOf);
        } else if (p.selectParam) {
            setParam(fullKey(p.selectParam), String(it.index));
        }
        st.current = it.index;
        /*
         * The chosen item can republish the whole contract — a different
         * soundfont has different presets — so let it be re-read.
         *
         * Clearing metaSettled is NOT enough on its own, and that gap is the
         * airwindows bug: maybeResettle only fires for an enum still showing a
         * placeholder, so a float-only contract re-latched on the next tick
         * having read nothing. armContractSettle is what actually books the
         * read.
         */
        armContractSettle();
        if (p.modeSelect) replanForMode();
        s.menuEntered = null;
        let target = -1;
        if (p.navigateTo) {
            /*
             * A level can produce TWO pages -- a preset browser and a knob
             * grid -- and naming it did not say which. Prefer the browser.
             *
             * This is obxd, reported from the device as "jump to category
             * lands on knobs, not the preset list": its `banks` level declares
             * navigate_to `root`, and root carries list_param/count_param AND
             * knobs. Filtering to PAGE_KNOBS could only ever find the grid, so
             * choosing a bank landed you on the sliders rather than in that
             * bank's presets. A chooser that filters a list means "now show me
             * the list" -- that is the whole reason it exists.
             *
             * Preferring rather than adding a `navigate_to: {level, kind}`
             * form is deliberate. Only three modules in the fleet declare
             * navigate_to at all, and the other two (303, jv880) name levels
             * with no preset page, so they are untouched -- while a new
             * declaration would repeat today's `options_as_string` lesson,
             * which was documented for months and set by nobody.
             */
            const at = (kind) => s.pages.findIndex((q) => q.level === p.navigateTo && q.kind === kind);
            target = at(PAGE_PRESET);
            if (target < 0) target = at(PAGE_KNOBS);
        }
        /*
         * A child selector navigates to ITS OWN level's parameters. Those are
         * the pages the choice just re-keyed, and there is nowhere else the
         * gesture could sensibly mean. Without this it fell through to
         * firstGrid and landed on the module's first page -- you chose Part 3
         * and were shown Main.
         */
        if (target < 0 && p.childOf) {
            target = s.pages.findIndex(
                (q) => q.level === p.childOf && q.kind === PAGE_KNOBS);
        }
        if (target < 0) target = firstGrid(s.pages);
        announce(it.label);
        /*
         * A door you were SENT to opens — see goToPage. Reported from the
         * device: "factory does dump me to presets, but shouldn't presets be
         * already active? I have to click into it." Entering writes nothing; a
         * browser auditions on TURN, so this hands you the jog without loading.
         */
        if (target >= 0) goToPage(target, { remember: false, enterIfDoor: true });
        return true;
    }

    /* ---------------------------------------------------------- presets */

    /** Live state for the preset page on screen, created on first sight. */
    function presetState(p) {
        const pg = p || page();
        if (!pg || pg.kind !== PAGE_PRESET) return null;
        let st = s.preset[pg.name];
        if (!st) st = s.preset[pg.name] = { count: 0, index: 0, name: null, read: 0 };
        return st;
    }

    /** "Fat Bass, 12 of 2427" — what the page says and what it announces. */
    function presetSpoken() {
        const st = presetState();
        if (!st) return "";
        const name = st.name || `Preset ${st.index + 1}`;
        return st.count > 0 ? `${name}, ${st.index + 1} of ${st.count}` : name;
    }

    /**
     * Move the selection, which LOADS that preset — the browser auditions, the
     * way the list editor always has.
     *
     * Writes the index and re-reads the name, so it costs one write and one
     * read per detent. That is affordable because it only happens while the
     * page is entered and the jog is being turned, and it is the whole point
     * of the gesture; it is not on the idle path.
     */
    function stepPreset(delta) {
        const p = page();
        const st = presetState(p);
        if (!st || !p || st.count <= 0) return false;
        let next = st.index + delta;
        if (next < 0) next = st.count - 1;
        if (next >= st.count) next = 0;
        if (next === st.index) return false;
        st.index = next;
        /*
         * A PENDING KNOB WRITE BELONGS TO THE PRESET YOU ARE LEAVING.
         *
         * Flushed BEFORE the index write, never after: writes land in order,
         * so a tweak still in flight would otherwise be applied on top of the
         * preset that had just replaced it -- one knob of the old sound
         * stamped onto the new one.
         */
        flushDueWritesUnconditionally();
        setParam(fullKey(p.listParam), String(next));
        /* Hold off the read cursor for the same reason a turned knob does: a
         * read issued before this write lands after it. */
        s.settleUntil[p.listParam] = s.tickCount + SETTLE_TICKS;
        const nm = getParam(fullKey(p.nameParam));
        st.name = (nm && nm.length) ? nm : null;
        /* The new preset can publish a different parameter set — that is what
         * a preset IS — so let the contract be re-read rather than leaving the
         * knob pages describing the preset you just left. Deadline, not an
         * immediate read: the module may still be loading it, and every detent
         * re-arms so a fast spin costs one read rather than one per step. */
        armContractSettle();
        /*
         * AND EVERY CACHED VALUE NOW DESCRIBES THE PRESET YOU JUST LEFT.
         *
         * Loading a preset changes every parameter at once, but this only
         * re-read the NAME, so the knob pages kept the numbers from before.
         * Nothing reads on the draw path -- values arrive on touch-down, on
         * the rotation, or in the entry warm -- and `onKnobTurn` steps FROM
         * the cached value, so the first knob move after choosing a preset
         * departed from the previous preset's number and wrote it back over
         * the one just loaded. Reported from hardware as "after changing a
         * preset the knob turns from the last value, not the preset's".
         *
         * `revalue()` is deliberately NOT used. It re-warms the current page,
         * and the current page is the browser: a fast spin down a preset list
         * would pay a page of reads per detent for values nobody is looking
         * at, and the module may still be loading the preset it was asked for.
         * Dropping the maps costs nothing, and the read cursor and the entry
         * warm refill them when a knobs page is actually reached.
         *
         * This is the same defect the snapshot recall has, arriving through a
         * different door -- see revalue(), whose comment asserted that a
         * preset load did not need it because it "comes back through the
         * browser". True of the User Presets VIEW, which re-enters and
         * replans; false of an in-grid preset PAGE, which never leaves.
         */
        s.values = Object.create(null);
        s.knobStates = Object.create(null);
        /* Throttled exactly as a turned knob is: a fast spin down a 2427-preset
         * list is hundreds of announcements a second, which no one can follow
         * and which competes with the redraw for the same tick. */
        const nowMs = now();
        if (nowMs - (s.lastAnnounceMs[p.listParam] || 0) >= ANNOUNCE_THROTTLE_MS) {
            s.lastAnnounceMs[p.listParam] = nowMs;
            announce(presetSpoken());
        }
        return true;
    }

    /**
     * One preset read per tick, cycling count -> index -> name.
     *
     * On the same budget as the knob cursor and for the same reason: three
     * synchronous round trips in one frame is most of the frame. The page
     * shows "--" until they land, which takes ~3 ticks.
     */
    function tickPreset(p) {
        const st = presetState(p);
        if (!st) return;
        const at = st.read % 3;
        st.read++;
        if (at === 0) {
            const c = getParam(fullKey(p.countParam));
            const n = parseInt(c, 10);
            if (isFinite(n) && n >= 0) st.count = n;
        } else if (at === 1) {
            /* Not while the user is turning: a read issued before the write
             * lands after it and drags the selection backwards, exactly as it
             * would for a knob. */
            if ((s.settleUntil[p.listParam] || 0) > s.tickCount) return;
            const v = getParam(fullKey(p.listParam));
            const n = parseInt(v, 10);
            if (isFinite(n) && n >= 0) st.index = n;
        } else {
            const nm = getParam(fullKey(p.nameParam));
            st.name = (nm && nm.length) ? nm : null;
            /*
             * The HEADER's name too, from this same read.
             *
             * s.presetName is otherwise only refreshed by the knob page's
             * rotation, and this branch returns before that -- so scrolling a
             * preset browser changed the sound while the header kept naming
             * the preset you started on, and it only caught up once you
             * navigated to the knobs. Reported from the device for airwindows,
             * whose browser is the module identity: "it only updates after
             * going to the knobs, not on preset change".
             *
             * Free: it is the read that just happened, not a new one. A
             * browser's name_param IS the name of the current selection, which
             * is exactly what the header wants -- airwindows spells it
             * `plugin_name` rather than `preset_name`, so keying off the name
             * the page declares is also what makes it work there.
             */
            if (st.name) s.presetName = st.name;
        }
    }

    /* Cursor per MENU page, by page NAME — page indices move on rebuild. */
    function menuIndex(p) {
        if (!p || p.kind !== PAGE_MENU) return 0;
        const n = (p.entries || []).length;
        const cur = s.menuCursor[p.name] || 0;
        return Math.max(0, Math.min(n - 1, cur));
    }
    function setMenuIndex(p, i) {
        if (!p || p.kind !== PAGE_MENU) return;
        const n = (p.entries || []).length;
        s.menuCursor[p.name] = Math.max(0, Math.min(n - 1, i));
    }
    /** The highlighted entry on a menu page, or null. */
    function menuEntry() {
        const p = page();
        if (!p || p.kind !== PAGE_MENU) return null;
        return (p.entries || [])[menuIndex(p)] || null;
    }

    /* ------------------------------------------------- knobs, as a list */

    /** Is THIS page a knob page being drawn as rows? Layout plus page kind. */
    function knobsAsList(p) {
        const pg = p === undefined ? page() : p;
        return !!(s.layout === LAYOUT_LIST && pg && pg.kind === PAGE_KNOBS
                  && Array.isArray(pg.keys) && pg.keys.some(Boolean));
    }

    /*
     * The page's params as rows, each carrying the KNOB SLOT it came from.
     *
     * A page's `keys` can be sparse — branchage's fourth page leaves knob
     * positions unassigned, and the grid draws those as gaps. A list has no
     * gaps, so row 3 of the list is not knob 3 of the page. Carrying the slot is
     * what lets every edit below be dispatched through the grid's own
     * onKnobTurn(slot, ...) instead of a parallel write path.
     */
    function knobRows(p) {
        const pg = p === undefined ? page() : p;
        if (!pg || pg.kind !== PAGE_KNOBS || !Array.isArray(pg.keys)) return [];
        const out = [];
        for (let i = 0; i < pg.keys.length; i++) {
            if (pg.keys[i]) out.push({ slot: i, key: pg.keys[i] });
        }
        return out;
    }
    function knobRowIndex(p) {
        const pg = p === undefined ? page() : p;
        if (!pg) return 0;
        const n = knobRows(pg).length;
        return Math.max(0, Math.min(n - 1, s.knobCursor[pg.name] || 0));
    }
    function setKnobRowIndex(p, i) {
        const pg = p === undefined ? page() : p;
        if (!pg) return;
        const n = knobRows(pg).length;
        s.knobCursor[pg.name] = Math.max(0, Math.min(n - 1, i));
    }

    /*
     * A row's value, as a string.
     *
     * `displayValue` is the renderer's own — the same function that fills the
     * grid's label band under a held knob and the held-knob header strip — so
     * there is exactly one reading of a value in the engine and the two layouts
     * cannot drift. It is deliberately reached by IMPORT rather than reproduced:
     * a second formatter here is the failure the whole one-list exercise exists
     * to prevent, and it would be invisible until someone declared a `unit`.
     *
     * The host formatter is asked for its "header" form, not its "cell" form,
     * for the same reason renderPageMovy asks the header for one: this is a
     * surface with room. That is the same split `short_options` makes for enums,
     * and it is the mechanism §5.5 relies on rather than a per-surface case.
     *
     * NO DEVICE READ HAPPENS HERE. Values come out of `s.values`, filled by the
     * staggered read cursor, exactly as the grid's do — a param read is ~2.8ms
     * against a 1.68ms whole-page render, so reading on the draw path would cost
     * more than the screen.
     */
    function knobRowValue(key) {
        const meta = s.metaIndex ? s.metaIndex.getOrGuess(key) : null;
        const raw = s.values[key] === undefined ? null : s.values[key];
        if (formatValue) {
            const resolved = formatValue(fullKey(key), raw, "header");
            if (resolved !== null && resolved !== undefined) return String(resolved);
        }
        return displayValue(raw, meta);
    }

    function knobListEntries(p) {
        const pg = p === undefined ? page() : p;
        return knobRows(pg).map(({ key }) => {
            const meta = s.metaIndex ? s.metaIndex.getOrGuess(key) : null;
            /* The FULL label, not labelForCell's five-character mnemonic: that
             * budget is a property of a 32px cell, and this row has ~90px. */
            return { name: (meta && (meta.label || meta.key)) || key,
                     value: knobRowValue(key) };
        });
    }

    /*
     * Landing on a row says what TOUCHING that knob says, plus the position.
     *
     * announceTouch is the shared utterance — name, value, and "click to open"
     * for an opaque one — so the list and the grid describe a param identically.
     * Position is appended because a list has one and a grid does not.
     */
    function announceKnobRow(p, at) {
        const pg = p === undefined ? page() : p;
        const rows = knobRows(pg);
        const r = rows[at];
        if (!r) return;
        const meta = s.metaIndex ? s.metaIndex.getOrGuess(r.key) : null;
        let spoken = s.values[r.key];
        if (formatValue) {
            const resolved = formatValue(fullKey(r.key), spoken, "header");
            if (resolved !== null && resolved !== undefined) spoken = resolved;
        }
        const dec = s.decorations ? s.decorations[r.slot] : null;
        announce(`${announceTouch(meta, spoken, r.slot, dec)}, ${at + 1} of ${rows.length}`);
    }

    /** Move the row cursor. No write — the value is not touched by moving to it. */
    function stepKnobRow(p, delta) {
        const pg = p === undefined ? page() : p;
        if (!knobRows(pg).length) return false;
        const before = knobRowIndex(pg);
        setKnobRowIndex(pg, before + delta);
        const at = knobRowIndex(pg);
        if (at === before) return false;
        announceKnobRow(pg, at);
        return true;
    }

    /**
     * Editing: the jog IS the knob.
     *
     * Not "like" the knob — it calls onKnobTurn with the row's own slot, so the
     * acceleration curve, the enum seeding, the write throttle, the settle
     * window, the pending-write flush, the visible_if re-plan and the throttled
     * announcement are all the ones the grid turn uses, because they are the
     * same call. There is no second step function and no second write path to
     * keep in step with it.
     */
    function knobEditStep(p, delta) {
        const pg = p === undefined ? page() : p;
        const r = knobRows(pg)[knobRowIndex(pg)];
        if (!r) return false;
        return onKnobTurn(r.slot, delta > 0 ? 1 : -1) !== null;
    }

    /*
     * A menu page is INERT until you enter it.
     *
     * The first cut had the jog drive the list whenever a menu was on screen,
     * which quietly gave the jog two meanings depending on which page you were
     * on — an invisible mode — and then needed Shift as an escape from the trap
     * that created. This way the jog means ONE thing everywhere: it pages.
     *
     * A menu is simply a door at page scale. It wears the same brackets a
     * divable cell wears, it is entered with the same click, and it is left
     * with Back — the identical grammar one level up. Inert, it is also a
     * preview: you can read the actions while paging past without engaging.
     */
    /*
     * Which page kinds are DOORS: inert on arrival, entered with a click, left
     * with Back.
     *
     * A menu was the first. A preset browser is the second, and wants it more:
     * paging onto one used to hand the jog straight to the preset list, so
     * scrolling past a synth's presets on the way somewhere else LOADED every
     * preset it passed. The jog means one thing everywhere — it pages — until
     * you have said otherwise by clicking in.
     */
    /*
     * A knob page is the fourth, and ONLY when it is drawn as a list.
     *
     * On the grid there is nothing to enter: the jog pages, the eight knobs are
     * the controls, and a click dives the cell under your hand. Drawn as rows
     * there IS a cursor, and handing the jog to it on arrival would give the jog
     * two meanings depending on which page you were on — the invisible mode this
     * whole door rule exists to prevent, and the reason paging past a preset
     * browser no longer auditions every preset it crosses.
     *
     * Deciding it here rather than at each of the six call sites is the point:
     * menuEntered, enterMenu, exitMenu, goToPage's enterIfDoor and the bracket
     * frame all follow from the one answer.
     */
    /*
     * A module-drawn page that declares `enterable`.
     *
     * ⚠ ASKED BEFORE THE PAGE_KNOBS LINE BELOW. A canvas page IS a PAGE_KNOBS
     * page -- the module paints the body and the level's knobs stay on the
     * encoders -- so the grid/list question would answer for it first and every
     * canvas door would be inert.
     */
    function canvasDoor(p) {
        return !!(p && p.canvas && p.canvas.enterable);
    }

    /*
     * Send one decoded gesture to a canvas door's module, as the CC it was.
     *
     * ⭑ A module may answer "I am done" rather than a value -- picking the
     * sample IS leaving the browser, and the consumer marks that on the result.
     * Leaving the door here rather than making the module ask twice is the same
     * courtesy the preset browser's click already pays.
     */
    function canvasPageMidi(p, data) {
        if (!canvasDoor(p) || typeof io.canvasPageHook !== "function") return undefined;
        const r = io.canvasPageHook(p.canvas, "onMidi", { source: "internal", data });
        if (r && typeof r === "object" && r.close === true) {
            s.menuEntered = null;
            announcePageChange();
        }
        return r;
    }

    function isDoor(p) {
        if (canvasDoor(p)) return true;
        if (p && p.kind === PAGE_KNOBS) return knobsAsList(p);
        return !!(p && (p.kind === PAGE_MENU || p.kind === PAGE_PRESET
                        || p.kind === PAGE_ITEMS));
    }
    function menuEntered() {
        const p = page();
        return !!(isDoor(p) && s.menuEntered === p.name);
    }
    /** Enter the menu on this page. False when there is nothing to enter. */
    function enterMenu() {
        const p = page();
        if (!isDoor(p)) return false;
        if (p.kind === PAGE_MENU && !(p.entries || []).length) return false;
        if (p.kind === PAGE_ITEMS) {
            const st = itemsState(p);
            if (!st || !st.list.length) return false;   /* nothing to choose from */
        }
        s.menuEntered = p.name;
        /* A canvas door carries no cursor of ours -- the module owns its own —
         * so none of the row bookkeeping below applies to it. */
        if (canvasDoor(p)) { announcePageChange(); return true; }
        if (p.kind === PAGE_KNOBS) {
            /* Entering hands over the ROW cursor, never the value: an arrival
             * writes nothing, the same rule a preset browser follows. */
            s.knobEditing = false;
            announceKnobRow(p, knobRowIndex(p));
            return true;
        }
        if (p.kind === PAGE_PRESET) {
            announce(`${p.name}, ${presetSpoken()}`);
            return true;
        }
        if (p.kind === PAGE_ITEMS) {
            const st = itemsState(p);
            const it = st && st.list[st.cursor];
            announce(it ? `${p.name}, ${it.label}, ${st.cursor + 1} of ${st.list.length}`
                        : `${p.name}, empty`);
            return true;
        }
        const e = menuEntry();
        if (e) announce(`${p.name}, ${e.label}${e.value ? ", " + e.value : ""}`);
        return true;
    }
    /** Leave the menu without activating anything. */
    function exitMenu() {
        if (!menuEntered()) return false;
        /*
         * ⭐ THE EXIT CONTRACT. A canvas door's module gets Back first:
         *
         *     handleBack() === true   "I went up a level"    -> stay in the door
         *     anything else           "I am at my top level" -> leave the door
         *
         * Without this, Back on an entered file browser would leave the BROWSER
         * rather than the folder — the same bug the whole feature exists to fix,
         * wearing the other half's clothes. The module writes one handleBack and
         * it means the same thing here as it does on a fullscreen dive.
         */
        if (canvasDoor(page()) && typeof io.canvasPageHook === "function" &&
            io.canvasPageHook(page().canvas, "handleBack", {}) === true) {
            return true;
        }
        /* Back steps out ONE level. Editing a value is inside the list, so the
         * first Back gives the jog back to the row cursor and the second leaves
         * the list — otherwise a mis-click would drop you off the page with the
         * jog still in edit mode as far as the user could tell. */
        if (s.knobEditing) {
            s.knobEditing = false;
            announceKnobRow(page(), knobRowIndex(page()));
            return true;
        }
        s.menuEntered = null;
        announcePageChange();
        return true;
    }

    function openPicker() {
        s.pickerEntries = groupIndex(s.pages);
        if (!s.pickerEntries.length) return false;
        /* Start on the section you are already in. */
        let cur = 0;
        for (let i = 0; i < s.pickerEntries.length; i++) {
            if (s.pickerEntries[i].index <= s.pageIndex) cur = i;
        }
        s.pickerIndex = cur;
        s.pickerOpen = true;
        announce(`Sections, ${s.pickerEntries[cur].name}, ${cur + 1} of ${s.pickerEntries.length}`);
        return true;
    }

    function closePicker() {
        if (!s.pickerOpen) return false;
        s.pickerOpen = false;
        announcePageChange();
        return true;
    }

    /** Commit the highlighted section and return to the grid. */
    function pickerSelect() {
        if (!s.pickerOpen) return false;
        const entry = s.pickerEntries[s.pickerIndex];
        s.pickerOpen = false;
        /* Naming a section in the picker is choosing it, not paging past it —
         * reported for airwindows, where Presets and Jump To Category are both
         * sections and both arrived shut. Same rule as navigate_to. */
        if (entry) goToPage(entry.index, { enterIfDoor: true });
        return true;
    }

    /* Keyed on level+kind, not level alone: a level can carry more than one
     * page kind sharing one level key (braids' root is both the "Presets"
     * PAGE_PRESET browser and the "Main" PAGE_KNOBS grid) — a level-only key
     * let memory of one hijack a jump to the other. Picking "Presets" from
     * the section list landed back on "Main" because sectionMemory["root"]
     * held the knobs page and restoreSection only checked level. */
    function sectionKey(p) { return p ? `${p.level}\u0000${p.kind}` : null; }

    /* Remember where you were within the current section. */
    function rememberSection() {
        const p = page();
        const key = sectionKey(p);
        if (p && p.level && key) s.sectionMemory[key] = s.pageIndex;
    }

    /* Landing on a section: return to the sub-page last used there. */
    function restoreSection(index) {
        const p = s.pages[index];
        const key = sectionKey(p);
        if (!p || !p.level || !key) return index;
        const remembered = s.sectionMemory[key];
        if (remembered === undefined) return index;
        const rp = s.pages[remembered];
        return (rp && sectionKey(rp) === key) ? remembered : index;
    }

    /** Jog: pages. With shift: whole levels, skipping continuations. */
    function onJog(delta, { shift = false } = {}) {
        if (s.hintLines) dismissHint();
        /* Paging away takes the parameter off the screen; the list goes with
         * it. (Also covers the section picker, which opens over the grid.) */
        s.peek = null;
        if (s.pickerOpen) {
            const n = s.pickerEntries.length;
            if (!n) return s.pageIndex;
            const before = s.pickerIndex;
            s.pickerIndex = Math.max(0, Math.min(n - 1, s.pickerIndex + (delta > 0 ? 1 : -1)));
            if (s.pickerIndex !== before) {
                const e = s.pickerEntries[s.pickerIndex];
                announce(`${e.name}, ${s.pickerIndex + 1} of ${n}`);
            }
            return s.pageIndex;
        }
        /* On a menu page the jog belongs to the LIST, not to the page set —
         * the entries are what you are navigating. Shift still pages out, so
         * the menu is never a trap. */
        const mp = page();
        /* Entered knob list: the jog is the row cursor, or — once a row has
         * been opened for editing — the knob itself. Shift still pages out, so
         * the page set is never unreachable. */
        /* Entered canvas door: the jog is the MODULE'S, handed over as the CC
         * the hardware actually sent so one script serves a page and a dive
         * without knowing which it is on. Shift still pages out. */
        if (canvasDoor(mp) && menuEntered() && !shift) {
            const d = delta > 0 ? Math.min(63, delta) : Math.max(-64, delta);
            canvasPageMidi(mp, [0xB0, 14, d >= 0 ? d : 128 + d]);
            return s.pageIndex;
        }
        if (knobsAsList(mp) && menuEntered() && !shift) {
            if (s.knobEditing) knobEditStep(mp, delta);
            else stepKnobRow(mp, delta > 0 ? 1 : -1);
            return s.pageIndex;
        }
        /* Entered items page: the jog moves the highlight. Nothing is written
         * until you click, so scrolling a soundfont list is free. */
        if (mp && mp.kind === PAGE_ITEMS && menuEntered() && !shift) {
            stepItems(delta > 0 ? 1 : -1);
            return s.pageIndex;
        }
        /* Entered preset page: the jog is the browser. Shift still pages out,
         * so the page set is never unreachable — same escape a menu has. */
        if (mp && mp.kind === PAGE_PRESET && menuEntered() && !shift) {
            stepPreset(delta > 0 ? 1 : -1);
            return s.pageIndex;
        }
        if (mp && mp.kind === PAGE_MENU && menuEntered() && !shift) {
            const n = (mp.entries || []).length;
            if (n > 0) {
                const before = menuIndex(mp);
                setMenuIndex(mp, before + (delta > 0 ? 1 : -1));
                const now = menuIndex(mp);
                if (now !== before) {
                    const e = mp.entries[now];
                    announce(`${e.label}${e.value ? ", " + e.value : ""}, ${now + 1} of ${n}`);
                }
                return s.pageIndex;
            }
        }

        if (!s.pages.length || delta === 0) return s.pageIndex;
        const before = s.pageIndex;
        rememberSection();
        s.pageIndex = shift ? restoreSection(stepLevel(s.pages, s.pageIndex, delta))
                            : step(s.pages, s.pageIndex, delta);
        if (s.pageIndex !== before) {
            s.cursor = 0;
            s.touched = -1;
            s.turnClaimMs = 0;
            /* Whatever the lane has not got to yet, read now — see
             * warmCurrentPage. Usually free: the lane keeps the page you are
             * jogging onto warm, so this makes no reads at all. */
            warmCurrentPage();
            /* One full pass for the page you arrived on before warming
             * anything else. A page of 8 knobs is 9 stops, ~0.16s. */
            s.prefetchHoldUntil = s.tickCount + PREFETCH_HOLD_TICKS;
            /* Leaving a page leaves the door it was. Without this, entering a
             * browser, Shift+jogging away and jogging BACK put you inside it
             * again without a click — the page had never been marked as left,
             * only navigated off. */
            s.menuEntered = null;
            announcePageChange();
        }
        return s.pageIndex;
    }

    /**
     * Jump straight to a page (from the index or group picker).
     *
     * `enterIfDoor` is the difference between arriving by PAGING and arriving
     * by CHOOSING. The jog is inert on a door until you click in, so that
     * paging past a preset browser cannot audition every preset it passes —
     * but a page you named, from a picker or by following a navigate_to, was
     * not passed, it was asked for. Needing a second gesture to make the first
     * one take effect is the bug; both of those callers opt in, and everything
     * that pages keeps the old rule.
     *
     * Deciding it HERE rather than at the call site is not tidiness: with
     * `remember` on, restoreSection can land you on a different page of the
     * section than the index you passed, so only this function knows what you
     * actually arrived at.
     *
     * The enter does the announcing when it happens — otherwise the reader
     * utters the item you chose, then the page name, then the entered list,
     * and only the last is news.
     */
    function goToPage(index, { remember = true, enterIfDoor = false } = {}) {
        /* Paging away cannot leave a menu entered — returning later would
         * silently hand the jog back to the list. (Page names are unique, so
         * this and "any index change" are the same rule; onJog carries the
         * equivalent clear.) */
        if (s.menuEntered && s.pages[index] && s.pages[index].name !== s.menuEntered) {
            s.menuEntered = null;
        }
        if (index === s.pageIndex) {
            /* Naming the page you are already on still means "open it". */
            if (enterIfDoor && isDoor(page()) && !menuEntered()) enterMenu();
            return s.pageIndex;
        }
        rememberSection();
        const target = Math.max(0, Math.min(s.pages.length - 1, index));
        s.pageIndex = remember ? restoreSection(target) : target;
        s.cursor = 0;
        s.touched = -1;
        s.turnClaimMs = 0;
        /* Same as onJog — and this is the path a far JUMP from the section
         * picker takes, where the lane has warmed nothing at all. */
        warmCurrentPage();
        /* Same hold as onJog: the arrived page owns the first full pass. */
        s.prefetchHoldUntil = s.tickCount + PREFETCH_HOLD_TICKS;
        /* enterMenu refuses an empty list, and then nobody has spoken yet. */
        if (!(enterIfDoor && isDoor(page()) && enterMenu())) announcePageChange();
        return s.pageIndex;
    }

    /*
     * Fire a write-only param, and stamp it so the button widget can flash.
     *
     * The wire value that fires it is the module's business
     * (["idle","trigger"], ["—","Rnd!"], ["Play","Save"] are all in the
     * fleet), so option 1 goes out through the ordinary enum wire, which
     * speaks whichever convention that module uses. Writing a bare "1" here is
     * exactly the bug that makes euclidrum randomise a kit when asked to do
     * nothing.
     *
     * The stamp APPENDS, it does not overwrite. A press must not cancel the
     * bursts already travelling — a fast double-tap should throw two rings,
     * not restart one. Trimmed to what can still be on screen, so the list
     * cannot grow.
     *
     * ONE function for both gestures on purpose. A click and a detent must put
     * the same value on the wire and the same stamp on screen; the ONLY thing
     * that differs between them is the cooldown, and that is applied by the
     * knob caller rather than here — so a click can never be rate-limited by
     * a knob's window, which is the regression a shared timer would invite.
     */
    function fireTrigger(key, meta, t) {
        if (meta.kind === KIND_ENUM && Array.isArray(meta.options) && meta.options.length > 1) {
            setParam(fullKey(key), enumWireValue(meta, 1));
            announce(`${meta.label}, ${meta.options[1]}`);
        } else {
            setParam(fullKey(key), "1");
            announce(`${meta.label}`);
        }
        const prev = s.triggerFiredAt[key] || [];
        s.triggerFiredAt[key] = prev
            .filter((p) => t - p < TRIGGER_BURST_KEEP_MS)
            .slice(-TRIGGER_BURST_MAX + 1)
            .concat(t);
    }

    /**
     * A physical knob moved. Applies the shared knob_engine so a value moves
     * identically here and in the list editor, writes through, and holds off
     * reads for that key until it settles.
     */
    /*
     * THE VALUE WE JUST WROTE, cached so the cell is steady between reads --
     * and UNDER A HELD STEP THAT IS THE LOCK, NOT THE BASE.
     *
     * Writing `s.values` while a step is held would leave the base cache
     * holding a number that only ever belonged to one step. Nothing re-reads a
     * key that already has a value until the cursor comes round to it, so the
     * knob would go on walking from that number after the finger came off, and
     * the base the user thinks they are editing would be a step's value.
     * Elektron's rule as well: a trig-held turn does not move the track value.
     *
     * `exact` is asserted because it is about to be true -- this write puts a
     * point ON that step.
     */
    function cacheWritten(key, wire) {
        if (s.heldStep >= 0) {
            /* THE WRITE CARRIES THE STEP IT WAS MADE UNDER.
             *
             * The p-lock decision used to be the shim's, read from whatever
             * step was held when the write ARRIVED -- and a knob write is
             * DEBOUNCED, so a write made under a step could land after the
             * finger left it and be taken for an ordinary track edit.
             * Converting on release only moved the race: tick() calls
             * flushDueWrites() ~90 lines BEFORE syncHeldStep(), so whichever
             * ran first that tick decided, and the leak went from "gaps 0-5"
             * to intermittent -- 13 of 30 trials, scattered across gaps 0-15.
             *
             * Provenance instead of ordering: the stamp travels WITH the
             * write, so no sequence of flush and sync can misattribute it, and
             * flushDueWritesUnconditionally (a module swap, a visible_if
             * re-plan) is covered by the same fact rather than needing its own
             * copy of the rule. */
            s.pendingStep[key] = s.heldStep;
            s.heldValues[key] = { value: wire, exact: true };
            const p = page();
            if (p) applyHeldDecorations(p);
            /* A REFUSED LOCK IS SAID OUT LOUD, because the fallback is
             * INVISIBLE and wrong: the shim writes the value to the TRACK when
             * it cannot place the step (no bar, a full store, a step outside
             * the clip), so the user hears the sound change, concludes the
             * lock took, and has in fact edited the value that plays on every
             * OTHER step.
             *
             * BUT NOT ON THIS TICK, AND NOT FROM THE REGISTERS ALONE.
             *
             * The check used to read `lanes:plock_reason` and
             * `lanes:plock_refused` immediately after the write. The param
             * channel is a request/response queue, not a function call: the
             * read can be served BEFORE the write it is asking about has been
             * applied, so what came back was the PREVIOUS gesture's outcome.
             * One genuine refusal then got re-reported on every later
             * gesture, forever -- reported from the device as "hank's tone
             * knob says can't automate, that's wrong", on a parameter that
             * locks perfectly well, and as the display being "inconsistent",
             * which is exactly what a race looks like from outside.
             *
             * So the gesture RECORDS what it needs and a later tick judges it,
             * with provenance rather than timing: `plock_seq` is bumped by the
             * shim only when a lock is CONFIRMED to have landed, so a counter
             * that moved is proof this write took, whatever the registers say.
             * Only when it has not moved are the registers worth reading -- so
             * a successful lock now costs no round trip at all, where it used
             * to cost two. */
            if (!s.stepRefusalChecked) {
                s.stepRefusalChecked = true;
                let seq = null;
                if (plockSeqOf) { try { seq = plockSeqOf(); } catch (e) { seq = null; } }
                s.pendingRefusal = { key, step: s.heldStep, seq,
                                     tick: s.tickCount };
            }
        } else {
            s.values[key] = wire;
        }
        s.settleUntil[key] = s.tickCount + SETTLE_TICKS;
    }

    function onKnobTurn(slot, direction, nowMs, { fine = false } = {}) {
        if (s.hintLines) dismissHint();
        const key = keyAt(slot);
        if (!key) return null;
        const meta = s.metaIndex.getOrGuess(key);

        /*
         * A TRIGGER fires on a detent, in EITHER direction.
         *
         * It has no value to walk, so there is no "up" and no "down" — the
         * momentary is the whole control, and reaching it should not require
         * the jog when your hand is already on the knob. Direction-sensitivity
         * would be worse than useless here: it would make half of every spin
         * do nothing, which reads as a dead knob.
         *
         * This sits AHEAD of the isTurnable swallow below because a trigger is
         * writeOnly and therefore not turnable — falling through would silently
         * eat the motion, which is exactly what it used to do.
         *
         * The gesture latch lives HERE and nowhere else: see
         * TRIGGER_KNOB_GESTURE_GAP_MS. Note it is applied BEFORE the header
         * claim as well, deliberately — a swallowed detent is not an
         * interaction, and letting it move the header would make a spin look
         * like it was doing something on every click of the encoder.
         */
        if (meta.writeOnly) {
            const t = nowMs === undefined ? now() : nowMs;
            /* The stamp is the last DETENT, not the last fire, which is what
             * makes this a latch rather than a rate limit: every detent
             * extends the gesture, so the clock only runs while the knob is
             * still. Written before the early return for exactly that reason. */
            const last = s.triggerKnobLastMs[key];
            /* A HELD KNOB NEVER TIMES OUT: the gap is only the backstop for a
             * missed touch. Held, a slow turn re-fired a TOGGLE straight back
             * (Radio Garden Play/Pause). Touch-down re-arms; see onKnobTouch. */
            const held = s.touchOrder.indexOf(slot) >= 0;
            const startsGesture = last === undefined
                || (!held && (t - last) >= TRIGGER_KNOB_GESTURE_GAP_MS);
            s.triggerKnobLastMs[key] = t;
            if (!startsGesture) return null;
            /*
             * A TRIGGER IS NOT LOCKED BY DEFAULT, and the default matters
             * because arming one is a brush of a knob.
             *
             * Under a held step the write becomes a p-lock, so a momentary
             * would re-fire at that step on EVERY pass -- measured on
             * `palette`, whose Main page carries `rnd_macro` on a knob: one
             * fire per loop, and twenty seconds later the patch had walked
             * through four unrelated sounds with no undo and no base value to
             * return to. Mechanically that is a per-step trig and it is right
             * for a retrig or a sample re-fire; as the behaviour every
             * write-only param gets for free, it is a trap, and the gesture
             * that arms it is indistinguishable from the one that fires it.
             *
             * So it does NOTHING and says so. A module that wants the trig
             * behaviour can ask for it later (`lockable: true`) -- opting in
             * is the direction this codebase has repeatedly wished it had
             * chosen.
             */
            if (s.heldStep >= 0 || liveHeldStep() >= 0) {
                notice("Triggers cannot be locked", 3000);
                announce("triggers cannot be locked to a step");
                return null;
            }
            if (!s.touchOrder.length) { s.touched = slot; s.turnClaimMs = t; }
            else if (s.touchOrder.indexOf(slot) >= 0) s.touched = slot;
            fireTrigger(key, meta, t);
            return null;
        }

        /* A filepath or canvas cannot be turned — it opens. Swallow the motion
         * rather than writing nonsense into it -- unless the HOST says a turn
         * on this door means something (io.turnDoor). The LFO target is the
         * case: a turn opens its picker and scrolls it. `held` because the
         * host's own touch tracking is not running while the grid owns input,
         * and it has to know whether a release is coming. */
        if (!isTurnable(meta)) {
            if (typeof io.turnDoor === "function") {
                io.turnDoor(fullKey(key), direction, slot, s.touchOrder.indexOf(slot) >= 0,
                            { key, meta });
            }
            return null;
        }

        const t = nowMs === undefined ? now() : nowMs;

        /* Turning claims the header: "last touched or MOVED" is the one you are
         * working on, and a knob can be turned without the capacitive touch
         * ever registering. It does not join touchOrder — nothing is being
         * held — so it stops leading the header as soon as a held knob does,
         * and if nothing is held it expires on its own (TURN_CLAIM_MS): there
         * is no release event coming for a knob no finger registered on. */
        if (!s.touchOrder.length) {
            s.touched = slot;
            s.turnClaimMs = t;
        } else if (s.touchOrder.indexOf(slot) >= 0) {
            s.touched = slot;
            s.turnClaimMs = 0;
        }
        /* A knob can be turned without the capacitive touch ever registering,
         * so the turn warms too -- otherwise the one gesture that reaches this
         * screen without a finger is the one that never gets a card. */
        warmCard(slot);

        /* ONE knob model, whatever the layout. There used to be two, and this
         * branch picked between them by layout -- a knob that behaves
         * differently depending on which screen you touched it from is a bug,
         * not a layout choice. See shared/knob_engine.mjs. */
        let st = s.knobStates[key];
        if (!st) {
            /* Turning a knob the read cursor has not reached yet is the one
             * case that reads here — and since that read IS from the device,
             * it is also allowed to settle the enum wire format, for a page
             * whose first gesture beats its first read. */
            /*
             * A TURN CONTINUES FROM WHAT THE CELL IS SHOWING, and while a step
             * is held that is the value LOCKED on that step -- not the base.
             *
             * This is the half that makes the gesture coherent rather than
             * merely visible, and it is Elektron's model: holding a trig shows
             * what that step will play, and an encoder turn edits THAT value.
             * Seeding from the base would jump the knob on the first detent --
             * from the lock you can see to a number you cannot -- and then
             * p-lock the jumped value, so what you see would contradict what
             * you get.
             *
             * An unlocked param under a held step still seeds from the base,
             * which is also Elektron: the first turn CREATES a lock starting
             * from what the track is doing.
             */
            const heldSeed = (s.heldStep >= 0 && s.heldValues[key])
                ? s.heldValues[key].value : undefined;
            let raw = heldSeed !== undefined ? heldSeed : s.values[key];
            if (raw === undefined) {
                raw = getParam(fullKey(key));
                learnEnumWireFormat(meta, raw);
            }
            /* An enum reported as a NAME is still an index to the engine —
             * Number("major") is NaN, which used to seed every such knob at
             * option 0 and jump the value on the first detent. */
            let start;
            if (meta.kind === KIND_ENUM) {
                const idx = enumIndexOf(meta, raw);
                start = idx >= 0 ? idx : 0;
            } else {
                /* A plain number keeps its sign — clamping to >= 0 here would
                 * seed a bipolar param (transpose, pan) at 0 instead of where
                 * it is. */
                const num = Number(raw);
                start = isFinite(num) ? num : 0;
            }
            st = s.knobStates[key] = knobInit(start);
        } else if ((s.settleUntil[key] || 0) <= s.tickCount && !s.pendingWrite[key]
                   && s.values[key] !== undefined
                   && !(s.heldStep >= 0 || liveHeldStep() >= 0)) {
            /*
             * THE INSTRUMENT MOVED THE VALUE, NOT THE KNOB: a knob state may
             * outlive a value the currently-loaded parameter chain no longer
             * holds, because the loaded editor shaper rewrites the parameter
             * BY ITSELF while the grid stands on the page -- an internal
             * transition reset, a quantizer, a guard that re-runs. The read
             * cursor follows the change (it re-reads into s.values), but
             * s.knobStates[key] still holds what the hand last stepped to --
             * so the first detent after touching the knob again steps FROM
             * the stale value and writes it straight back, un-doing the very
             * change the user just watched happen.
             *
             * This is the same defect revalue() exists for ("a change made
             * from OUTSIDE this controller"), arriving through a door
             * revalue() cannot see: the change was CAUSED by a write this
             * controller itself made (a sister parameter whose write retriggers
             * the editor shaper), not by a recall or a preset load, so nobody
             * called it. Those handlers drop the whole maps because every
             * value changed at once; here we don't know WHICH values changed,
             * so instead of a page-wide read storm we reconcile ONE knob
             * against the value the read cursor already carries, and only
             * for the knob being turned.
             *
             * Guards, each load-bearing:
             *  - settleUntil: a value inside its own settle window is the
             *    write this gesture just made, still in flight -- adopting the
             *    last pre-write read would undo the user's own detent.
             *  - pendingWrite: same, before it has even been flushed.
             *  - no step held: a turn under a held step edits the LOCK, and
             *    that write lands in heldValues, never in s.values -- which
             *    still says the BASE. Comparing the two would snap the lock
             *    back to the track on every pause longer than the settle
             *    window.
             *  - the difference must survive the WIRE: the knob state
             *    carries a remainder finer than the decimals a float is
             *    written with (a shift-fine detent on a 0..0.5 float is
             *    0.00025), so 0.20025 against the "0.200" it just wrote is
             *    not the instrument moving anything. Comparing raw numbers
             *    threw that remainder away on every pause, and a slow fine
             *    turn never moved at all.
             * A realized difference ALWAYS reseeds to the reported value, for
             * enums (resolved through the wire format, unknown names ignored)
             * and floats/integers alike: the reported value is the truth, and
             * knobInit's homing state makes the first detent continue exactly
             * from where the sound is -- the same property the seeding branch
             * above already promises.
             */
            const raw = s.values[key];
            if (meta.kind === KIND_ENUM) {
                const idx = enumIndexOf(meta, raw);
                if (idx >= 0 && idx !== Math.round(Number(st.value)))
                    st = s.knobStates[key] = knobInit(idx);
            } else {
                const num = Number(raw);
                if (isFinite(num) && formatParamForSet(num, meta)
                                     !== formatParamForSet(st.value, meta))
                    st = s.knobStates[key] = knobInit(num);
            }
        }

        /*
         * Fine adjust, on shift. Holding shift already reveals
         * every value, so precision mode and "show me the numbers" are the same
         * gesture -- which is what you want when chasing a value.
         *
         * Passed through for EVERY type. It used to be gated to floats here on
         * the reasoning that an int moves in whole units and an enum in whole
         * options, so there is nothing finer. That is wrong on both counts once
         * the step is normalised to the range: a 0..20000 int moves 100 at a
         * time coarse, and an enum is gated at 4 detents per option, so both
         * have a finer setting to give and shift did nothing at all on them.
         */
        const value = knobStep(st, meta, direction, t, fine);
        const wire = formatParamForSet(value, meta);

        /*
         * THE PEEK: an enum's option list, raised by the turn itself.
         *
         * It writes nothing and reads nothing. `value` is the index the knob
         * engine has just produced and `meta.options` came from cached
         * chain_params, so the overlay is free — which matters, because an IPC
         * read (~2.8 ms) costs more than rendering the entire screen (1.68 ms).
         * test_enum_peek.sh asserts the zero.
         *
         * Two options is the floor: a one-option enum is not a list, and an
         * enum declaring none has nothing to show. readOnly and writeOnly are
         * already excluded by meta.divable.
         *
         * The else branch is not tidiness. Turning a NEIGHBOUR must take the
         * list down — left up it would be describing a parameter your hand has
         * left, which is a wrong reading rather than a stale-looking one.
         */
        /*
         * A KEY THE PAGE ALREADY DRAWS BIG DOES NOT PEEK.
         *
         * The peek exists because a 30px cell cannot show a list or a
         * waveform. When the graphic has been given more than one cell — see
         * gatherGroupMembers — it has the room, and covering the page with a
         * panel would replace something legible with something no more
         * informative, while hiding the rest of the row.
         */
        /*
         * ...AND A LIST DOES NOT PEEK AT ALL.
         *
         * Same rule as drawnWide one paragraph down, applied to the whole
         * layout instead of to one graphic: the peek exists because a 30px
         * GRID CELL cannot show a word. A list row already prints the option
         * in full, right-aligned beside its label, so the panel covers a
         * legible answer with the same answer -- and takes the four rows
         * around it with it.
         *
         * It is worst exactly where it is least needed. Global Settings is
         * pinned to the list, and `skipback_shortcut` is two options: turning
         * it blanked the screen to spell "Cap / Vol+Cap" over a row already
         * reading "Skipback: Vol+Cap". Reported from the device as a menu that
         * should not be there.
         *
         * Gated on s.layout rather than on knobsAsList(): the turn has already
         * established that this is a knobs page with a key under the cursor,
         * and the question here is only what the layout can SHOW.
         */
        /*
         * ...AND A PARAM THAT SAYS SO DOES NOT PEEK.
         *
         * `peek: false` is the contract's own answer, for an enum whose square
         * already says everything: two short words ("UNI"/"BI", "FRE"/"SYN")
         * that flip on the next detent. The panel for those covers the page
         * to show the one other word, on the control most likely to be
         * flipped back and forth. allowEnumPeek is the host's version of the
         * same question; this one travels with the declaration, so every
         * host drawing the contract agrees.
         */
        if (s.layout !== LAYOUT_LIST
            && meta.divable && meta.kind === KIND_ENUM
            && !drawnWide(key) && !drawnAsSwitch(key) && !drawnBig(meta)
            && Array.isArray(meta.options) && meta.options.length >= 2
            && meta.peek !== false
            && !(allowEnumPeek && allowEnumPeek(fullKey(key), meta) === false)) {
            const pi = Math.round(Number(value));
            s.peek = {
                key,
                title: meta.name || key,
                options: meta.options,
                index: (isFinite(pi) && pi >= 0 && pi < meta.options.length) ? pi : 0,
                at: t,
            };
        } else {
            s.peek = null;
        }

        cacheWritten(key, wire);
        /*
         * `commit: "release"` — the cell, the header and the peek follow the
         * knob, but the DEVICE hears only where it stops.
         *
         * For a key whose every value is a consequence, not a position. An LFO
         * target is the case: writing each option a turn passes over re-routes
         * the modulation to every parameter on the way, so scrolling from
         * Cutoff to Resonance would briefly wobble the forty in between.
         * Held in pendingWrite, which release already flushes — see
         * onKnobTouch — and flushDueWrites backstops a turn the cap sensor
         * never saw.
         */
        const releaseCommit = meta.commit === "release";
        if (releaseCommit) s.releaseTurnMs[key] = t;
        /* Throttled — see SETPARAM_THROTTLE_MS. A miss is never lost: it is
         * left in pendingWrite for tick() to flush once the window passes,
         * and onKnobTouch(false) flushes immediately on release. */
        const lastWrite = s.lastWriteMs[key] || 0;
        if (!releaseCommit && t - lastWrite >= SETPARAM_THROTTLE_MS) {
            s.lastWriteMs[key] = t;
            delete s.pendingWrite[key];
            delete s.pendingStep[key];
            /* Named, not plain: see writeUserValue. This branch is the one the
             * leak survived in. */
            writeUserValue(key, wire, s.heldStep >= 0 ? s.heldStep : -1);
        replanIfCondition(key);
        } else {
            s.pendingWrite[key] = wire;
        }
        /* Throttled — see ANNOUNCE_THROTTLE_MS. A continuous fast turn still
         * announces regularly, just not once per raw MIDI detent. */
        const lastAnnounce = s.lastAnnounceMs[key] || 0;
        if (t - lastAnnounce >= ANNOUNCE_THROTTLE_MS) {
            s.lastAnnounceMs[key] = t;
            announce(announceTurn(meta, wire, s.heldStep));
        }
        return wire;
    }

    /**
     * Set an enum to a chosen OPTION INDEX, as an option picker does.
     *
     * The same tail as onKnobTurn — format, cache, settle, write, re-plan —
     * minus the knob engine, because a picker has no running numeric state to
     * carry: it hands over an index straight out of a list.
     *
     * Two details that are not decoration:
     *
     *   the write goes through enumWireValue, so a plugin that only accepts
     *   option NAMES gets a name. Writing String(index) here is exactly the
     *   chord bug, and a picker is where it is most tempting.
     *
     *   the knob state for this key is DROPPED. It was seeded from the value
     *   before the picker ran, so the first detent afterwards would step from
     *   there and snap the value back to where the user had just moved it away
     *   from. It is re-seeded from s.values on the next turn.
     *
     * The wire format is NOT learned here: `s.values` holds writes the grid
     * made as well as reads from the device, and learning from our own write
     * is a verdict that makes itself true. Detection belongs on the read
     * cursor and on the picker-open read (see onClick).
     */
    function commitEnum(key, index) {
        const meta = key ? s.metaIndex.getOrGuess(key) : null;
        if (!meta || meta.kind !== KIND_ENUM) return null;
        let i = Math.round(Number(index));
        if (!isFinite(i)) return null;
        const n = Array.isArray(meta.options) ? meta.options.length : 0;
        if (n > 0) i = Math.max(0, Math.min(n - 1, i));
        const wire = enumWireValue(meta, i);
        cacheWritten(key, wire);
        s.lastWriteMs[key] = now();
        delete s.pendingWrite[key];
        delete s.knobStates[key];
        setParam(fullKey(key), wire);
        replanIfCondition(key);
        return wire;
    }

    /**
     * Write a plain value chosen OUTSIDE a turn -- a host list that picked a
     * file, say -- through the same tail commitEnum uses, so the cell shows
     * it at once and the knob state does not snap back to the old one.
     */
    function commitValue(key, value) {
        if (!key) return null;
        const wire = String(value);
        cacheWritten(key, wire);
        s.lastWriteMs[key] = now();
        delete s.pendingWrite[key];
        delete s.knobStates[key];
        setParam(fullKey(key), wire);
        replanIfCondition(key);
        return wire;
    }

    /*
     * A key that gates visibility has changed — re-plan, because the params it
     * hides or reveals are not otherwise reachable.
     *
     * Called from the READ cursor and from every WRITE. Read-only was not
     * enough: turning the gating knob updates s.values immediately, so when the
     * cursor next reads that key nothing has "changed" and the re-plan never
     * fired. Switching an LFO to Sync left the Hz cell on screen — the value had
     * moved and the page had not.
     */
    /*
     * Re-plan from the cached contract with the current mode.
     *
     * Same operation replanIfCondition performs for a visibility change -- the
     * hierarchy and chain_params are already in hand, so this costs no device
     * reads -- but unconditional, because a mode changes the walk ROOT and
     * therefore every page, not just which of them are visible.
     */
    function replanForMode() {
        if (!s.hierarchy) return;
        /* This IS a plan, so it settles anything a write owed — leaving the
         * flag set would spend the next tick re-planning what just ran, and if
         * the shapes disagree, reanchor and reset the cursor for it. */
        s.replanOwed = false;
        const planned = planPages({
            hierarchy: s.hierarchy, chainParams: s.chainParams,
            mode: s.lastLoadOpts && s.lastLoadOpts.mode,
            visible: s.lastLoadOpts && s.lastLoadOpts.visible,
            trailingMenus: trailingMenus(),
            paginate: s.paginate,
        });
        if (!planned.pages.length) return;   /* never plan from nothing */
        s.pages = planned.pages;
        s.fingerprint = planned.fingerprint;
        /* The plan on screen is now this mode's, so the next reload compares
         * against it. Without this the mode the reload reads back differs from
         * the one recorded and it re-plans once for nothing. */
        s.plannedMode = s.lastLoadOpts && s.lastLoadOpts.mode;
        s.conditionKeys = planned.conditionKeys || new Set();
        s.plannedGates = null;
        s.values = Object.create(null);
        s.knobStates = Object.create(null);
        s.cursor = 0;
        s.pageIndex = firstGrid(s.pages);
    }

    /*
     * Re-evaluate ONLY the trailing pages, in place.
     *
     * Not a re-plan: replanForMode resets pageIndex to firstGrid and
     * replanIfCondition reanchors, and both would move you off the page you
     * are standing on — which is exactly the page whose rows just changed,
     * because you are the one who changed them (pressing Save on a "User
     * Presets" page). Costs no device reads: the rows come from the host's
     * own state, not from the module.
     *
     * Reuses buildTrailingPages/makeClaimer rather than re-deriving the
     * trailing pages by hand, so the entry transform and the name-collision
     * loop stay defined exactly once, in page_plan.mjs.
     */
    function refreshTrailing() {
        /* Mirrors replanForMode's own guard: with no hierarchy there is
         * nothing this component declared to rebuild against, and s.pages
         * defaults to [] — without this a call before load() would replace
         * that empty set with a lone trailing page and no non-trailing pages
         * under it. */
        if (!s.hierarchy) return;
        const nonTrailing = s.pages.filter((p) => !p.trailing);
        const claim = makeClaimer(new Set(nonTrailing.map((p) => p.name)));
        /* built.warnings is dropped here, same as at every other plan site in
         * this file — page_controller.mjs never surfaces planPages' warnings
         * array; only validate_contract.mjs and preview.mjs consume it. */
        const built = buildTrailingPages(trailingMenus(), claim);
        s.pages = nonTrailing.concat(built.pages);
        if (s.pageIndex >= s.pages.length) s.pageIndex = Math.max(0, s.pages.length - 1);
    }

    /*
     * A condition key changed, so the page plan may be stale. Mark it owed and
     * let tick() do it ONCE, rather than re-planning on every write.
     *
     * WHY: this used to call planPages() synchronously on each write to a
     * condition key, and an encoder sweep is a burst of CCs — a continuous
     * cell emits hundreds per turn. So turning a knob that gates other params
     * re-planned the whole module once per detent, before anything was drawn.
     *
     * Measured on a Move with DR32, whose send-effect page gates its cells on
     * the send's mode: 26 condition evaluations per planning pass, and 2912
     * evaluations inside a single 10.6 ms tick — 112 complete planning passes,
     * each doing the level walk, the group gather, the row alignment and the
     * fingerprint. The picker did not read as slow, it read as a hang.
     *
     * Marking is not planning: flushReplan() below does the work.
     */
    function replanIfCondition(key) {
        if (!s.conditionKeys.has(key)) return;
        /*
         * ...AND ONLY WHEN THE VALUE MOVED.
         *
         * An enum is gated at four detents per option, so most writes in a
         * turn repeat the value the plan was built from ("Host Host Host
         * Manual"), and every one of them bought a full planPages pass: 40
         * passes for 10 changes in a 120-detent sweep. On the Move that is the
         * whole cost of turning a gating enum -- OTLP measured flushReplan at
         * 9.5 ms a tick, 340 ms of every second of the turn, the grid down
         * from ~56 fps to ~36 on exactly the knobs whose page also re-lays
         * out. Reported as an enum that "skips, flickers and snaps back".
         *
         * Compared against s.values because that is what the writer just
         * cached and what the evaluator reads first. A key the stamp has never
         * seen (null stamp, or a key absent when the plan ran) still re-plans.
         * test_visible_if_replan_no_host_reads.sh.
         */
        if (s.plannedGates && s.plannedGates.has(key)
            && s.plannedGates.get(key) === s.values[key]) return;
        s.replanOwed = true;
    }

    /* Record what the condition keys held for the plan just built. */
    function stampPlannedGates() {
        const m = new Map();
        for (const k of s.conditionKeys) if (k in s.values) m.set(k, s.values[k]);
        s.plannedGates = m;
    }

    /*
     * Run the plan the writes above asked for — at most one per tick, whatever
     * the burst looked like.
     *
     * Called from tick(), which every consumer calls before render(), so a gate
     * that flips is reflected in the same frame the user sees. Deferring past
     * the draw would show one stale frame per flip.
     */
    function flushReplan() {
        if (!s.replanOwed) return;
        s.replanOwed = false;
        replanNow();
    }

    function replanNow() {
        /* Mirrors replanForMode's and refreshTrailing's guard, and deferring is
         * what makes it reachable: load()'s "different component, contract read
         * failed" branch flushes its pending writes — which can mark a plan
         * owed against the OLD conditionKeys — and only then clears hierarchy,
         * so the next tick would plan from nothing. */
        if (!s.hierarchy) { s.replanOwed = false; return; }
        /* Any plan pays the debt, wherever it was raised. */
        s.replanOwed = false;
        const oldPages = s.pages, oldIndex = s.pageIndex;
        const planned = planPages({
            hierarchy: s.hierarchy, chainParams: s.chainParams,
            mode: s.lastLoadOpts && s.lastLoadOpts.mode,
            visible: s.lastLoadOpts && s.lastLoadOpts.visible,
            trailingMenus: lastTrailingMenus(),
            paginate: s.paginate,
        });
        if (planned.pages.length !== oldPages.length ||
            planned.pages.some((p, i) => (p.keys || []).join() !== ((oldPages[i] || {}).keys || []).join())) {
            s.pages = planned.pages;
            s.conditionKeys = planned.conditionKeys || new Set();
            s.pageIndex = reanchor(oldPages, oldIndex, s.pages);
            s.cursor = 0;
        }
        stampPlannedGates();
    }

    /**
     * Forget every held knob.
     *
     * Called when the grid hands off to another screen: the note-off for the
     * knob you were holding goes to THAT screen, never back to the grid, so
     * without this the cell stays highlighted for the rest of the session.
     * Holding Target and clicking it is exactly that sequence.
     */
    function clearTouch() {
        s.touchOrder.length = 0;
        s.touched = -1;
        s.turnClaimMs = 0;
    }

    /*
     * Capacitive touch. Down announces the full name and value.
     *
     * TOUCH IS A SET, not a slot. Hands have more than one finger: hold one
     * knob, touch a second, release the second, and the first is still held —
     * but a single `touched` index had already been overwritten and then
     * cleared, so the knob under your finger stopped being highlighted.
     *
     * `touchOrder` keeps every knob currently down, in the order they were
     * touched. Every one of them highlights; the header follows the LAST one
     * touched or turned, which is the one you are actually working on.
     */
    function onKnobTouch(slot, down) {
        if (s.hintLines) dismissHint();
        /* THE PICK, while Delete is held over a held step: this knob's lock on
         * this step goes. On the TOUCH, not the turn -- a turn under a held
         * step writes a p-lock, so asking for a turn here would create the
         * thing it is meant to remove. */
        /* ...AND WITH NO STEP HELD, the whole lane.
         *
         * Asked of the HOST, not tracked from the CC. CC 119 only reaches this
         * controller when a step is down or the module declared
         * `claims_edit_ccs` -- 9W9 declares neither -- so a flag set from the
         * CC would never once be true on the modules this is for. That is the
         * "a grid feature is unreachable until the shim forwards its CC" trap,
         * and this feature walked straight into it before the shim started
         * publishing the byte (shadow_control_t.delete_held).
         *
         * The step branch below runs after, so the two can never both fire: a
         * held step always means "on this step". */
        if (down && deleteHeldOf() && !sceneArmedOf() &&
            !(s.heldStep >= 0 || liveHeldStep() >= 0)) {
            if (clearParamLane(slot)) return;
        }
        if (down && s.stepClear && (s.heldStep >= 0 || liveHeldStep() >= 0)) {
            const k = keyAt(slot);
            if (k && clearHeldStep(k)) {
                s.stepClear.picked = true;
                const m = metaAt(slot);
                const label = (m && (m.name || m.label)) || k;
                const n = s.lastCleared;
                if (n === 0) {
                    notice("No " + String(label) + " lock on this step");
                    announce("no " + label + " lock on this step");
                } else if (n > 0) {
                    notice(String(label) + " automation cleared");
                    announce(label + " cleared");
                } else {
                    notice("Clear sent, result unknown");
                    announce("clear sent, result unknown");
                }
                return;
            }
        }
        /* A finger on a knob means you are aiming, not reading — and if it is a
         * different knob the list is describing a parameter you have left. */
        s.peek = null;
        /* Reaching for a knob is an unambiguous "I want the grid", so it
         * dismisses the picker rather than leaving you in a modal you have to
         * back out of first. */
        if (down && s.pickerOpen) closePicker();
        if (!down) {
            const at = s.touchOrder.indexOf(slot);
            if (at >= 0) s.touchOrder.splice(at, 1);
            /* The header falls back to whatever is still held, not to nothing. */
            s.touched = s.touchOrder.length ? s.touchOrder[s.touchOrder.length - 1] : -1;
            /* A real hold outranks and cancels any pending turn-claim. */
            s.turnClaimMs = 0;
            /* Release flushes immediately rather than waiting out
             * SETPARAM_THROTTLE_MS — the hand has stopped, so there is no
             * more flooding to protect against, and the settled value should
             * land on the device the instant you let go, not up to 20ms
             * later. */
            const key = keyAt(slot);
            /*
             * LETTING GO ENDS THE GESTURE, immediately.
             *
             * The trigger latch clears itself after TRIGGER_KNOB_GESTURE_GAP_MS
             * of stillness, which is a fallback for a cap sensor that never
             * registered. A release is the real boundary and it is unambiguous:
             * the hand is off the knob, so the next detent is a new gesture and
             * should fire at once rather than waiting out a timer.
             *
             * The gap stays as the backstop for exactly the reason the knob
             * card keeps its decay — a touch that the sensor misses must not
             * strand the feature.
             */
            if (key) delete s.triggerKnobLastMs[key];
            if (key) delete s.releaseTurnMs[key];
            if (key && s.pendingWrite[key] !== undefined) {
                setParam(fullKey(key), s.pendingWrite[key]);
                replanIfCondition(key);
                s.lastWriteMs[key] = now();
                delete s.pendingWrite[key];
            }
            return;
        }
        if (s.touchOrder.indexOf(slot) < 0) s.touchOrder.push(slot);
        s.touched = slot;
        s.turnClaimMs = 0;
        /* The load lives on the gesture, never on the draw. See warmCard. */
        warmCard(slot);
        const key = keyAt(slot);
        /* A TOUCH BEGINS A TRIGGER GESTURE. Paired with the held-knob latch in
         * onKnobTurn: a stamp left by an untouched spin, or by a release the
         * sensor dropped, must not swallow the first detent of this touch. */
        if (key) delete s.triggerKnobLastMs[key];
        const meta = metaAt(slot);
        const dec = s.decorations ? s.decorations[slot] : null;
        /* Whatever the header is about to show is what gets spoken — a routing
         * read out as "fx1" is no more use by ear than it is by eye. */
        let spoken = key ? s.values[key] : null;
        if (formatValue && key) {
            const resolved = formatValue(fullKey(key), spoken, "header");
            if (resolved !== null && resolved !== undefined) spoken = resolved;
        }
        announce(announceTouch(meta, spoken, slot, dec));
    }

    /**
     * Click on a knob's cell. A DIVABLE param (filepath, canvas, string, and a
     * ranged wav_position) asks the caller to open the editor the list view
     * already has. The controller never opens it itself — that screen belongs to
     * the host.
     *
     * Gated on meta.divable rather than kind === OPAQUE so a wav_position, which
     * is a turnable number, still opens its waveform editor on click while the
     * knob keeps driving it.
     */
    function onClick(slot) {
        /* A menu page has no knobs, so the click has exactly one meaning:
         * activate the highlighted entry. The controller does not perform it —
         * the host owns whatever Save or Knob Mapping means, same rule that
         * keeps it out of the editors. */
        const mp = page();
        /*
         * A preset page: the first click goes IN, the second says done.
         *
         * Done means the first grid page, not "nothing". You came here to
         * choose a sound and the browser loads as you scroll, so by the time
         * you click there is nothing left to commit — what you want next is
         * the knobs for the preset you just landed on. Leaving you in the
         * browser makes the click do nothing and the page feel like somewhere
         * you are stuck, with only Back to get out and Back only ever going
         * backwards.
         *
         * Back still steps out in place, for when you were only looking.
         */
        /*
         * A canvas door: the first click ENTERS, and after that every click is
         * the module's — handed over as CC 3, the byte the jog actually sends,
         * so a script written for a fullscreen dive works here untouched.
         *
         * ⚠ BEFORE the kind branches below, because a canvas page IS a
         * PAGE_KNOBS page and would otherwise dive the cell under your hand.
         */
        if (canvasDoor(mp)) {
            if (!menuEntered()) { enterMenu(); return null; }
            canvasPageMidi(mp, [0xB0, 3, 127]);
            return null;
        }
        if (mp && mp.kind === PAGE_ITEMS) {
            if (!menuEntered()) { enterMenu(); return null; }
            commitItem();
            return null;
        }
        if (mp && mp.kind === PAGE_PRESET) {
            if (!menuEntered()) { enterMenu(); return null; }
            s.menuEntered = null;
            const grid = firstGrid(s.pages);
            if (grid >= 0 && grid !== s.pageIndex) goToPage(grid, { remember: false });
            else announcePageChange();
            return null;
        }
        if (mp && mp.kind === PAGE_MENU) {
            /* First click enters the menu; the next activates the entry under
             * the cursor. The same two-step a divable cell has (hold, then
             * click) and the picker has (open, then choose). */
            if (!menuEntered()) { enterMenu(); return null; }
            const e = menuEntry();
            if (!e) return null;
            s.pending = { action: "menu", entry: e, level: mp.level };
            return s.pending;
        }
        /*
         * A knob page drawn as a LIST. The click means exactly what it means on
         * the grid — it just takes its param from the CURSOR instead of from
         * the knob under your hand, because on this layout there is no hand on a
         * knob to take it from.
         *
         * So the ladder below is not a second interaction model:
         *
         *   shut          click opens the list (a door, see isDoor)
         *   a TRIGGER     fires, exactly as the grid's cell does
         *   a DIVABLE     opens its editor or its enum picker, same pending
         *                 intent, same options payload, so the host opens the
         *                 same screen from either layout
         *   anything else turnable hands the jog to the value, which is the one
         *                 thing the grid does with a physical knob and a list
         *                 has to say some other way
         *
         * An OPAQUE row therefore has NO jog behaviour at all, which is the same
         * answer the grid gives: isTurnable is false for it, onKnobTurn already
         * swallows the motion, and the click that opens its editor is the whole
         * interaction. It is not made turnable here to give the jog something to
         * do — inventing an interaction for one layout is how the two surfaces
         * would come apart.
         */
        if (knobsAsList(mp)) {
            if (!menuEntered()) { enterMenu(); return null; }
            const r = knobRows(mp)[knobRowIndex(mp)];
            if (!r) return null;
            if (s.knobEditing) {
                /* Done. Values are written as they move, so there is nothing to
                 * commit — this only gives the jog back to the row cursor. */
                s.knobEditing = false;
                announceKnobRow(mp, knobRowIndex(mp));
                return null;
            }
            /*
             * A TWO-OPTION enum is FOCUSED here, not flipped and not opened.
             *
             * On the grid the click flips it, because the knob under your hand
             * is already the direct control and the flip only saves the second
             * gesture. A list has no knob under your hand: every other row is
             * click-to-focus-then-jog, so a row that instead changed value the
             * instant you clicked it would be the one row with no focus state
             * at all. Reported from the device as exactly that — "just show it
             * focus and let jog change it. then it's the same gesture for each
             * row. otherwise it's invisible."
             *
             * `flipsOnClick` is what widens the gate, which keeps the two
             * surfaces reading from ONE definition of "this enum is a
             * two-way": the grid flips that set and the list focuses it, and
             * neither can drift into disagreeing about WHICH params they are.
             * Longer enums still open the picker — a focus-and-jog over 47
             * Braids models is the thing the picker was built to replace.
             */
            const rmeta = s.metaIndex ? s.metaIndex.getOrGuess(r.key) : null;
            if (rmeta && !rmeta.writeOnly && isTurnable(rmeta)
                && (!rmeta.divable || flipsOnClick(rmeta))) {
                s.knobEditing = true;
                announceKnobRow(mp, knobRowIndex(mp));
                return null;
            }
            /* Trigger or divable: fall through to the grid's own handling with
             * the cursor's slot. */
            slot = r.slot;
        }

        let key = keyAt(slot);
        let meta = metaAt(slot);
        if (!key || !meta) return null;

        /* A TRIGGER fires — a click is the whole interaction, with no
         * cooldown, because one press is one gesture. See fireTrigger.
         *
         * Under a held step it refuses, for the reason the TURN does: the
         * write would become a p-lock and the momentary would re-fire at that
         * step on every pass. Both entry points need it -- guarding only the
         * turn leaves the same trap one gesture away. */
        if (meta.writeOnly) {
            if (s.heldStep >= 0 || liveHeldStep() >= 0) {
                notice("Triggers cannot be locked", 3000);
                announce("triggers cannot be locked to a step");
                return null;
            }
            fireTrigger(key, meta, now());
            return null;
        }

        /*
         * A cell with no door of its own, drawn as part of a sample graphic,
         * opens the GRAPHIC'S door — granny's `spray`, which is a plain float
         * inside the waveform strip. See vizDiveTarget: the redirect is one
         * definition shared with the footer hint and the corner brackets, so
         * all three agree about which cells are doors.
         *
         * The intent that goes out names the ANCHOR, not the cell clicked, so
         * every consumer downstream — the editor entry, the return-to-caller
         * bookkeeping, the announcement — is the unchanged position path and
         * knows nothing about this.
         */
        if (!meta.divable) {
            const via = diveTargetAt(slot);
            if (!via) return null;
            key = via;
            meta = s.metaIndex.getOrGuess(via);
        }
        /*
         * An enum opens a list of its OPTIONS, so the intent carries the list
         * and where in it we currently are — the host should not have to spend
         * an IPC read to find out what the cursor already knows.
         *
         * The read below is the exception, and it is also the only honest place
         * left to settle the wire format for a page whose first gesture beats
         * its first read: it comes from the DEVICE. Learning from s.values
         * would risk learning from a value the grid itself wrote.
         */
        if (meta.kind === KIND_ENUM && Array.isArray(meta.options)) {
            let raw = s.values[key];
            if (raw === undefined) {
                raw = getParam(fullKey(key));
                learnEnumWireFormat(meta, raw);
            }
            const idx = enumIndexOf(meta, raw);
            const at = idx >= 0 ? idx : 0;
            /*
             * TWO OPTIONS: THE CLICK SETS IT. There is no list.
             *
             * A picker over two items is a menu whose entire content is the
             * value you can already see and the one other value there is, and
             * it costs two gestures to reach a state one gesture can describe.
             * Reported from the device as exactly that — "if an option has two
             * values, clicking it should change the option ... we don't need a
             * whole menu for two items", against Mirror Display and
             * Move->Schwung.
             *
             * Deliberately NOT limited to booleans. `drawnAsSwitch` splits
             * Off/On from a two-way CHOICE (Mix/Reverb, Saw/Square) and that
             * split is right for the PEEK, which exists to show a word the cell
             * has no room for. It is wrong here: the cost being removed is the
             * second gesture, and a choice pays it exactly as a switch does.
             * The new value lands in the cell either way, which is the same
             * feedback the list would have given after one more click.
             *
             * It also cannot fire anything by accident — a trigger is
             * writeOnly and returned above, and a readout is not divable and
             * never reaches here.
             */
            if (flipsOnClick(meta)) {
                const next = at === 0 ? 1 : 0;
                commitEnum(key, next);
                announce(`${meta.label}, ${meta.options[next]}`);
                return null;
            }
            s.pending = { action: "open", key, fullKey: fullKey(key), meta,
                          options: meta.options.slice(), index: at };
            return s.pending;
        }
        s.pending = { action: "open", key, fullKey: fullKey(key), meta };
        return s.pending;
    }

    function takePending() {
        const p = s.pending;
        s.pending = null;
        return p;
    }

    /**
     * The live enum peek, or null. See ENUM_PEEK_MS.
     *
     * Expiry is evaluated on READ rather than on a timer, for the same reason
     * knobCardActive does it: there is no tick guaranteed to run between the
     * last detent and the next draw, so a timer-cleared peek could still be
     * drawn once after it expired. A stale overlay drawn once is a wrong
     * reading, not a late one.
     *
     * Costs nothing: every field was resolved by the turn that set it.
     */
    function enumPeek() {
        if (!s.peek) return null;
        if (now() - s.peek.at > ENUM_PEEK_MS) { s.peek = null; return null; }
        return s.peek;
    }

    /**
     * Take the peek down. True if there was one, so Back can consume the press.
     *
     * Goes through enumPeek() rather than testing `s.peek` directly: an expired
     * peek is not a layer, and treating it as one would eat a Back the user
     * meant for the view — the same wrong-reading-not-late-reading distinction
     * enumPeek exists to make.
     */
    function dismissPeek() {
        if (!enumPeek()) return false;
        s.peek = null;
        return true;
    }

    /* -------------------------------------------------- instance copy/clear */

    /*
     * HOLD COPY (or DELETE), THEN PICK AN INSTANCE.
     *
     * A drum rack's oldest gesture: hold Copy, hit a pad, hit another -- the
     * second now sounds like the first. Generic here, for any child level: the
     * SOURCE is the instance focused when Copy goes down; every instance that
     * becomes focused while it is held is PASTED into (Delete: CLEARED). Focus
     * moves however it moves for this module -- a pad hit through
     * child_index_param, or the picker -- so the gesture never needs to know
     * what a pad is. Undo (once) restores the last instance overwritten.
     *
     * WHAT IS COPIED. The level's `child_copy_keys` in declared order, else the
     * level's own params. An explicit list exists because "what the page shows"
     * is a weak default: a pad's level-affecting params with no cell (a gain, a
     * velocity depth) would be silently skipped and the copy would be quieter
     * than its source, and a key that is a POINTER (a position in this pad's
     * folder) would be copied as a number and point somewhere else. Order is
     * write order, so a module lists the sample first.
     *
     * CLEAR writes each key's declared `default`; a key with none is left
     * alone, and a filepath with none is written "" (no file is its empty).
     *
     * The buttons reach the grid only for a module declaring
     * capabilities.claims_edit_ccs -- Move keeps them otherwise -- so a module
     * opts in to this exactly by opting in to those buttons.
     */
    function instanceLevel() {
        const p = page();
        return (p && p.childLevel && p.level) ? { name: p.level, def: p.childLevel } : null;
    }
    function copyKeysFor(def) {
        const declared = Array.isArray(def.child_copy_keys) ? def.child_copy_keys : null;
        const keys = declared || (def.params || []).map((p) => (typeof p === "string" ? p : (p && p.key)));
        return keys.filter((k) => typeof k === "string" && k.length);
    }
    function wireFor(def, index, key) { return resolveChildKey(def, index, key) || key; }
    /*
     * WHICH INSTANCE THE MODULE IS ON *NOW*, not which one the rotation last
     * heard about.
     *
     * `childIndexFor` answers from `s.childIndex`, which syncChildIndexFromModule
     * refreshes on ONE stop of the read rotation -- once every keys.length + 1
     * ticks, ~150 ms on an eight-key drum page. That cadence is right for
     * following a played pad on the page and wrong for this gesture twice over:
     * the SOURCE would be the pad focused before the one you just hit, and a
     * second tap inside the same window would be invisible, so "hold Copy and
     * tap four pads" pasted into the last one only. Both were reproduced against
     * this controller.
     *
     * So the gesture reads the selector itself: one round-trip per tick, and
     * ONLY while a button is held -- the poll below returns before this on every
     * other tick of the session. A level with no `child_index_param` (the picker
     * is the only way in) has nothing to read and keeps the cache, which the
     * picker writes synchronously.
     *
     * The answer is adopted into `s.childIndex` so the page follows it too:
     * without that, dropChildLevelCache would re-warm the instance the cache
     * still believed in and show the wrong pad's values over the write we just
     * made.
     */
    function liveChildIndex(def, level) {
        const idxParam = childIndexParam(def);
        if (!idxParam) return childIndexFor(level);
        const raw = getParam(`${s.prefix}:${idxParam}`);
        const i = childIndexFromWire(def, raw);
        if (i === null) return childIndexFor(level);   /* tri-state: not an answer */
        if (i !== childIndexFor(level)) s.childIndex[level] = i;
        return i;
    }
    /*
     * A snapshot, or NULL if any key's read did not complete.
     *
     * The tri-state again, and it is load-bearing here: dropping a failed key
     * silently produced a paste that left the target's own value in place --
     * a pad copied without its sample -- while the notice still said PASTED.
     * `""` is a VALUE (a filepath with no file) and is kept; only null/undefined
     * is a read that did not answer, and one of those voids the whole snapshot,
     * because a partial copy is indistinguishable from a whole one afterwards.
     */
    function readInstance(def, index, keys) {
        const snap = Object.create(null);
        for (const k of keys) {
            const v = getParam(`${s.prefix}:${wireFor(def, index, k)}`);
            if (v === null || v === undefined) return null;
            snap[k] = String(v);
        }
        return snap;
    }
    function writeInstance(def, index, snap) {
        for (const k of Object.keys(snap)) setParam(`${s.prefix}:${wireFor(def, index, k)}`, snap[k]);
    }
    function clearedInstance(keys) {
        const snap = Object.create(null);
        for (const k of keys) {
            const m = s.metaIndex ? s.metaIndex.getOrGuess(k) : null;
            if (m && m.default !== undefined && m.default !== null) snap[k] = String(m.default);
            else if (m && (m.type === "filepath" || m.type === "file")) snap[k] = "";
        }
        return snap;
    }
    /*
     * `prompt: true` marks the "PICK A TARGET" line, which belongs to the HOLD
     * and is dropped when the button comes up. A RESULT ("PASTED PAD 2") must
     * outlive the release -- the release is how you finish the gesture, so
     * clearing every notice there meant the confirmation was only ever visible
     * while you kept the button down.
     */
    function notice(text, ms, prompt) {
        s.notice = { text, until: now() + (ms || 1200), prompt: !!prompt };
    }

    /** Copy (60) / Delete (119) / Undo (56). Returns whether the event was taken. */
    /*
     * REMOVE WHAT IS LOCKED ON THE HELD STEP.
     *
     * There was no grain for this at all: `clear`, `clear_clip`, `clear_param`
     * and `clear_target` each take a whole lane or more, so getting rid of one
     * bad p-lock meant throwing away that parameter's entire automation.
     *
     * Elektron removes a lock by PRESSING THE ENCODER of the parameter, and
     * Move has no encoder press -- the only press is the jog. So the gesture
     * is the one this grid already uses for instance copy/clear: hold DELETE,
     * then PICK. A knob touch picks that parameter; releasing Delete without
     * picking clears the whole step. The notice says so, because a gesture
     * nobody can discover is one nobody uses.
     *
     * The step->phase translation is the shim's, through the same function the
     * WRITE uses, so what a clear removes from is by construction the step a
     * p-lock would have written to.
     */
    function clearHeldStep(key) {
        if (s.heldStep < 0 && liveHeldStep() < 0) return false;
        /* `<target> <param>`, split off the full key rather than rebuilt: the
         * chain's lane store is keyed by exactly those two fields, and a
         * second way of deriving them is a second thing to get wrong -- the
         * same rule the p-lock write follows. */
        let arg = "";
        if (key) {
            const fk = fullKey(key);
            const colon = fk.indexOf(":");
            if (colon <= 0) return false;
            arg = fk.substring(0, colon) + " " + fk.substring(colon + 1);
        }
        setParam("lanes:clear_step", arg);
        /* AND HOW MANY POINTS ACTUALLY WENT. `lanes:cleared` exists for this
         * exact reason -- the chain writes it unconditionally, so a second
         * press answers 0 rather than repeating the first one's number -- and
         * nothing read it. Both notices fired on "a step was held and the key
         * split", which is true of a clear that removed nothing, so the UI
         * said "Step automation cleared" whether or not it had. Reported from
         * the device as "it says it cleared it, but holding the step again
         * still shows it", which is indistinguishable from a broken clear and
         * is how a reporting bug gets chased as a behavioural one.
         *
         * The tri-state applies as everywhere: a read that did not complete is
         * NOT zero, and must not be reported as "nothing was there". */
        const rawCleared = getParam("lanes:cleared");
        const cleared = (rawCleared === null || rawCleared === undefined ||
                         rawCleared === "") ? -1 : Number(rawCleared);
        s.lastCleared = isFinite(cleared) ? cleared : -1;
        /* AND THE MAP IS NOW WRONG. It is fetched once per held-step gesture
         * and the clear happens INSIDE one, so the strip went on showing a
         * mark for automation that had just been deleted -- for as long as the
         * finger stayed down, which is exactly when the user is looking at it
         * for confirmation. Invalidating rather than re-reading here: the next
         * frame refetches, off the draw path, and one clear costs one read
         * instead of one per cleared key. */
        s.lockMapFor = -1;
        if (key) delete s.heldValues[key];
        else for (const k in s.heldValues) delete s.heldValues[k];
        const p = page();
        if (p) applyHeldDecorations(p);
        /* The values the cells fall back to are the BASE, which the rotation
         * has not necessarily read since the lock was showing. Dropping them
         * makes it re-read rather than show a number that was never the
         * track's. */
        if (key) delete s.values[key]; else for (const k of (p ? p.keys : [])) delete s.values[k];
        return true;
    }

    /*
     * DELETE + A KNOB, WITH NO STEP HELD: this knob's whole automation for
     * this clip goes.
     *
     * The third of a set that reads as one sentence once it is complete -- the
     * held STEP narrows the clear to a step, the KNOB narrows it to a
     * parameter:
     *
     *     Delete + step, release    everything on that step
     *     Delete + step + knob      that knob, on that step
     *     Delete + knob             that knob's whole lane for this clip
     *
     * On the TOUCH, not the turn, for the same reason the step pick is: a turn
     * would write a value on the way to deleting one.
     *
     * It ANNOUNCES WHAT IT REMOVED and stays undoable (`lanes:undo`, which
     * clear_param snapshots into). A brush of a knob while Delete is held
     * would otherwise wipe a lane silently, and "silently" is the part that
     * makes it unrecoverable in practice -- you cannot undo what you did not
     * know happened.
     */
    function clearParamLane(slot) {
        const key = keyAt(slot);
        if (!key) return false;
        const fk = fullKey(key);
        const colon = fk.indexOf(":");
        if (colon <= 0) return false;
        setParam("lanes:clear_param",
                 fk.substring(0, colon) + " " + fk.substring(colon + 1));
        /* The count, for the same reason the step clear needs one: a clear
         * that reports success without one cannot be told from a clear that
         * removed nothing. A read that did not complete is a THIRD answer. */
        const raw = getParam("lanes:cleared");
        const n = (raw === null || raw === undefined || raw === "")
                ? -1 : Number(raw);
        const cleared = isFinite(n) ? n : -1;

        const m = metaAt(slot);
        const label = (m && (m.name || m.label)) || key;
        if (cleared === 0) {
            notice("No " + String(label) + " automation in this clip");
            announce("no " + label + " automation in this clip");
        } else if (cleared > 0) {
            notice(String(label) + " automation cleared");
            announce(label + " automation cleared");
        } else {
            notice("Clear sent, result unknown");
            announce("clear sent, result unknown");
        }
        /* The map and the cached values are now wrong in exactly the way they
         * are after a step clear -- same invalidation, same reasons. */
        s.lockMapFor = -1;
        delete s.heldValues[key];
        delete s.values[key];
        const p = page();
        if (p) applyHeldDecorations(p);
        return true;
    }

    function onEditCc(cc, down) {
        /* UNDO IS NOT HANDLED HERE, and the attempt is worth recording.
         *
         * Routing CC 56 to `lanes:undo` while a step is held looked right --
         * the real automation undo is several screens away in Slot Settings --
         * and the handler never ran: with a step held, Copy and Delete reach
         * this function (235 and 176 bytes drawn on the panel) and Undo
         * arrives nowhere, while Move does not get it either once the shim
         * claims it. Rather than ship a button that does nothing, the shim no
         * longer claims 56 and Undo is Move's again. Re-adding this branch
         * without first explaining why 56 is forwarded differently from 60 and
         * 119 will reproduce the dead button.
         */
        if (cc === 56) {
            if (!down) return true;
            const u = s.editUndo;
            if (!u) { notice("Nothing to undo"); return true; }
            writeInstance(u.def, u.index, u.snap);
            s.editUndo = null;
            if (childIndexFor(u.level) === u.index) dropChildLevelCache(u.level);
            notice("Undone " + childLabel(u.def, u.index));
            announce("undone");
            return true;
        }
        /* COPY is CLAIMED and inert. Elektron copies a trig's locks with the
         * trig and we have no such verb yet -- but leaving the button
         * unclaimed is not neutral: it reaches Move, which DUPLICATES THE
         * CLIP and selects the duplicate, so the next p-lock addresses a
         * different clip than the one being edited. Saying "not yet" is the
         * honest failure; doing something destructive is not. */
        if (cc === 60 && (s.heldStep >= 0 || liveHeldStep() >= 0)) {
            if (down) { notice("Copying locks is not supported yet"); announce("copying locks is not supported yet"); }
            return true;
        }
        if (cc === 119 && (down ? (s.heldStep >= 0 || liveHeldStep() >= 0)
                                : !!s.stepClear)) {
            if (down) {
                s.stepClear = { picked: false };
                notice("Clear step: touch a knob, or release for all", 4000, true);
                announce("clear step, touch a knob, or release for all");
            } else {
                const picked = s.stepClear.picked;
                s.stepClear = null;
                if (s.notice && s.notice.prompt) s.notice = null;
                if (!picked) {
                    clearHeldStep(null);
                    /* NAME WHAT HAPPENED. "Nothing to clear" is a useful
                     * answer and was being reported as success; an unreadable
                     * count is a third thing again and must not claim
                     * either. */
                    const n = s.lastCleared;
                    if (n === 0) {
                        notice("Nothing locked on this step");
                        announce("nothing locked on this step");
                    } else if (n > 0) {
                        notice("Step automation cleared (" + n + ")");
                        announce("step automation cleared, " + n);
                    } else {
                        notice("Clear sent, result unknown");
                        announce("clear sent, result unknown");
                    }
                }
            }
            return true;
        }
        if (cc !== 60 && cc !== 119) return false;
        const kind = cc === 60 ? "copy" : "clear";
        if (!down) {
            if (s.editGesture && s.editGesture.kind === kind) {
                s.editGesture = null;
                if (s.notice && s.notice.prompt) s.notice = null;
            }
            return true;
        }
        const lvl = instanceLevel();
        if (!lvl) return false;                      /* not on an instance page: Move keeps it? no -- claimed; just inert */
        const keys = copyKeysFor(lvl.def);
        if (!keys.length) return false;
        const from = liveChildIndex(lvl.def, lvl.name);
        let snap = null;
        if (kind === "copy") {
            snap = readInstance(lvl.def, from, keys);
            /* Nothing is armed from a source we could not read. Arming anyway
             * would paste whatever partial answer arrived into every instance
             * picked afterwards, and report each one as a copy. */
            if (!snap) { notice("Read failed"); announce("read failed"); return true; }
        }
        s.editGesture = { kind, level: lvl.name, def: lvl.def, keys, from, last: from, snap };
        const label = childLabel(lvl.def, from).toUpperCase();
        notice(kind === "copy" ? `Copy ${label}: pick a target` : "Clear: pick a target", 4000, true);
        announce(kind === "copy" ? `copy ${childLabel(lvl.def, from)}, pick a target` : "clear, pick a target");
        return true;
    }

    /** Once per tick: a focus change while Copy/Delete is held applies the gesture. */
    function serviceEditGesture() {
        const g = s.editGesture;
        if (!g) return;
        const idx = liveChildIndex(g.def, g.level);
        if (idx === g.last) return;
        g.last = idx;
        if (g.kind === "copy" && idx === g.from) return;   /* pasting onto the source is a no-op */
        /* The undo snapshot is taken FIRST and the write only happens if it
         * came back whole: an overwrite we cannot put back is the one outcome
         * this gesture must not produce silently. The instance is skipped and
         * named, and the gesture stays armed for the next pick. */
        const before = readInstance(g.def, idx, g.keys);
        const label = childLabel(g.def, idx).toUpperCase();
        if (!before) { notice(label + ": read failed", 4000); announce("read failed"); return; }
        writeInstance(g.def, idx, g.kind === "copy" ? g.snap : clearedInstance(g.keys));
        s.editUndo = { level: g.level, def: g.def, index: idx, snap: before };
        dropChildLevelCache(g.level);               /* the grid is showing the instance just written */
        notice((g.kind === "copy" ? "Pasted " : "Cleared ") + label, 4000);
        announce((g.kind === "copy" ? "pasted " : "cleared ") + childLabel(g.def, idx));
    }

    /** A one-line floating notice, drawn over the page while it lasts. */
    /* HOW LONG BEFORE A WRITE'S OUTCOME IS READABLE.
     *
     * The write crosses the param channel and is applied on the SPI callback;
     * a frame is ~2.9 ms and a tick is ~23 ms, so one tick is already several
     * frames. Three, because the cost of waiting is nothing (the user is still
     * turning) and the cost of asking early is reading the PREVIOUS gesture's
     * registers and calling a working parameter broken. */
    const REFUSAL_JUDGE_TICKS = 3;
    /* WITHOUT THE COUNTER THE DELAY IS ALL THERE IS, so it has to outlast the
     * channel's own deadline. A param request gives up at 100 ms; a tick is
     * ~23 ms, so three ticks (~70 ms) is INSIDE that window -- a write still
     * in flight would be judged by the registers of the one before it, which
     * is the bug this fixes, reappearing for exactly the consumers that
     * cannot prove otherwise. A module binding this controller from its own
     * ui_chain.js is in that position, so it waits longer instead. */
    const REFUSAL_JUDGE_TICKS_NO_SEQ = 8;

    /* Judge the refusal recorded by the last p-lock write. See the recording
     * site in writeUserValue for why this is not done inline. */
    function judgePendingRefusal() {
        const pr = s.pendingRefusal;
        if (!pr) return;
        const wait = (pr.seq !== null && plockSeqOf)
            ? REFUSAL_JUDGE_TICKS : REFUSAL_JUDGE_TICKS_NO_SEQ;
        if (s.tickCount - pr.tick < wait) return;
        s.pendingRefusal = null;

        /* THE COUNTER IS THE ANSWER WHEN WE HAVE IT. `plock_seq` moves only
         * when the shim confirms a lock landed, so a move is proof this write
         * took -- and proof costs no round trip, where the old check spent two
         * on every gesture including the ones that worked. */
        if (pr.seq !== null && plockSeqOf) {
            let now = null;
            try { now = plockSeqOf(); } catch (e) { now = null; }
            if (now !== null && now !== pr.seq) return;
        }

        const why = getParam("lanes:plock_reason");
        const refused = getParam("lanes:plock_refused");
        /* Tri-state: a read that did not complete says NOTHING about the
         * lock, and turning it into a refusal is how a channel hiccup becomes
         * an accusation. Only a served, non-zero code speaks. */
        const bad = (why && !/^0 /.test(why)) ? why : null;
        const bad2 = (refused && !/^0 /.test(refused)) ? refused : null;
        if (!bad && !bad2) return;
        const token = String(bad || bad2)
            .replace(/^-?\d+\s*/, "").replace(/_/g, " ");
        const msg = plockRefusalText(token);
        notice("Not locked: " + msg, 4000);
        announce("not locked, " + msg);
        if (typeof console !== "undefined" && console.log) {
            console.log("plock-refused key=" + pr.key + " step=" + pr.step +
                        " reason=" + JSON.stringify(why) +
                        " refused=" + JSON.stringify(refused));
        }
    }

    /* THE REASON IN THE USER'S WORDS, not the enum's.
     *
     * The refusal codes are named for the code path that raised them, and one
     * of them reached the device as "NOT LOCKED: UNKNOWN PARAM" -- which says
     * nothing about what the user did or what to do instead, and reads as an
     * internal error rather than as an answer. `unknown_param` means the chain
     * has no such parameter to automate; `no_clip` means the step belongs to
     * no clip; `store_full` means this lane is out of points.
     *
     * An unrecognised token is passed through rather than replaced: a code
     * added later must still say SOMETHING, and a token is more use than a
     * blank. */
    const PLOCK_REFUSAL_TEXT = {
        "unknown param": "can't automate this",
        "no clip":       "no clip on this track",
        "store full":    "lane is full",
        "bad request":   "step not recognised",
        "bad index":     "not a step on this grid",
        "no bar":        "no bar on screen",
        "no grid":       "step grid unknown",
        "multi page":    "bar spans pages",
        "outside clip":  "past the clip's end",
        /* Once one code, "clip pending", printed as "new clip, try again in
         * a moment" -- which a user with NO clip got on every refused lock.
         * The live model ended the new-clip wait; see step_plock.h. */
        "no model":      "Move's song not readable",
    };
    function plockRefusalText(token) {
        const t = String(token || "").trim().toLowerCase();
        return PLOCK_REFUSAL_TEXT[t] || t;
    }

    /* WRAP AT THE FRAME, because a notice is a SENTENCE now.
     *
     * The old box was one line wide enough for its text or the frame, and it
     * clipped in silence past that: "Step automation cleared" is ~138px in the
     * 5x7 font against a 128px screen, so the last word simply was not there.
     * Which is the same class of defect as the footer dropping a hint pair --
     * a message that cannot say it did not fit.
     *
     * Greedy word wrap, measured with the caller's own textWidth so the answer
     * is in PIXELS rather than characters; a single word too long for the line
     * is left to overflow rather than broken mid-word, since every notice this
     * draws is prose. Capped at three lines, which is 40px of a 64px screen --
     * past that it is a screen, not a notice. */
    const NOTICE_MAX_LINES = 3;
    function noticeLines(ctx, text, maxW) {
        const measure = (t) => (typeof ctx.textWidth === "function")
            ? ctx.textWidth(t) : String(t).length * 6;
        const words = String(text).split(/\s+/).filter(Boolean);
        const lines = [];
        let cur = "";
        for (const w of words) {
            const next = cur ? cur + " " + w : w;
            if (cur && measure(next) > maxW) {
                lines.push(cur);
                cur = w;
                if (lines.length === NOTICE_MAX_LINES) break;
            } else {
                cur = next;
            }
        }
        if (cur && lines.length < NOTICE_MAX_LINES) lines.push(cur);
        return lines.length ? lines : [String(text)];
    }

    function drawNotice(ctx) {
        const n = s.notice;
        if (!n) return false;
        if (now() >= n.until) { s.notice = null; return false; }
        if (!ctx || typeof ctx.fillRect !== "function" || typeof ctx.print !== "function") return false;
        /* Centred in the PAGE'S FRAME, the same rect a floating card is centred
         * in: an embedded consumer (a module binding this controller from its
         * own ui_chain.js) draws the grid into a region and owns the chrome
         * around it, so a notice centred on the panel lands on somebody else's
         * pixels. Defaults to the whole panel for the full-screen host. */
        const fr = s.frameRect;
        const fx = fr && Number.isFinite(fr.x) ? fr.x : 0;
        const fy = fr && Number.isFinite(fr.y) ? fr.y : 0;
        const W = fr && fr.w > 0 ? fr.w : (ctx.width || 128);
        const H = fr && fr.h > 0 ? fr.h : (ctx.height || 64);
        const text = String(n.text);
        const measure = (t) => (typeof ctx.textWidth === "function")
            ? ctx.textWidth(t) : String(t).length * 6;
        /* The widest line the box may hold: the frame less its border and the
         * 4px of air on each side that `print` is offset by. */
        const maxTextW = Math.max(8, W - 4 - 8);
        const lines = noticeLines(ctx, text, maxTextW);
        let widest = 0;
        for (const l of lines) widest = Math.max(widest, measure(l));
        const w = Math.min(W - 4, widest + 8);
        const h = 5 + lines.length * 8;
        const x = fx + Math.floor((W - w) / 2), y = fy + Math.floor((H - h) / 2);
        ctx.fillRect(x, y, w, h, 0);
        ctx.fillRect(x, y, w, 1, 1); ctx.fillRect(x, y + h - 1, w, 1, 1);
        ctx.fillRect(x, y, 1, h, 1); ctx.fillRect(x + w - 1, y, 1, h, 1);
        for (let i = 0; i < lines.length; i++)
            ctx.print(x + 4, y + 3 + i * 8, lines[i], 1);
        return true;
    }

    /* --------------------------------------------------------- presentation */

    /** Arm the first-run hint. Ignored once it has been shown and dismissed. */
    function showHint(lines, title) {
        if (s.hintShown) return false;
        s.hintLines = { lines, title };
        return true;
    }

    function dismissHint() {
        if (!s.hintLines) return false;
        s.hintLines = null;
        s.hintShown = true;
        return true;
    }

    /**
     * Re-read the live value of up to MOD_FAST_READS_PER_TICK modulated keys.
     *
     * `values` stays the BASE — what the user dialled in and what a turn edits
     * — and these are the effective values a source is currently driving the
     * param to, drawn as a dot on the arc. Keeping them apart is the whole
     * point: with the pointer chasing an LFO you cannot see what you set.
     *
     * Skips a key that is being turned, for the same reason the value cursor
     * does (`settleUntil`): a read issued before the turn lands after it.
     */
    /*
     * The step-held reads, as the decorations the renderer already draws.
     *
     * `decorations[slot] = {locked, value}` exists for a sequencer's parameter
     * locks and draws exactly what is wanted here: the locked value in the
     * cell, a top-left corner mark, graphics standing down so a picture
     * spanning four cells cannot hide which of them is locked. The screen
     * reader reads them too. So this is a wiring job and not a drawing one.
     *
     * A CALLER'S OWN DECORATIONS WIN. A tool that sets them is describing its
     * own locks, and silently replacing those with ours would be a worse bug
     * than the missing feature. `heldDecOwned` is what lets the release clear
     * only what we installed.
     */
    function applyHeldDecorations(p) {
        if (s.decorations && !s.heldDecOwned) return;
        let any = false;
        const dec = [];
        for (let i = 0; i < p.keys.length; i++) {
            const k = p.keys[i];
            const h = k ? s.heldValues[k] : null;
            if (!h) { dec.push(null); continue; }
            any = true;
            dec.push({ locked: true, value: h.value, exact: h.exact });
        }
        if (any) { s.decorations = dec; s.heldDecOwned = true; }
        else if (s.heldDecOwned) { s.decorations = null; s.heldDecOwned = false; }
    }

    /* The finger moved to another step, or came off one. Everything read for
     * the old step is about a different phase now, so it goes -- a stale lock
     * shown on the wrong step is the one outcome worse than no lock at all. */
    function syncHeldStep(p) {
        let now = -1;
        try { now = heldStepOf(); } catch (e) { now = -1; }
        if (typeof now !== "number" || !(now >= 0)) now = -1;
        if (now === s.heldStep) return;
        /*
         * THE LAST DETENT MUST NOT LEAK INTO THE TRACK VALUE.
         *
         * A knob turn is DEBOUNCED (SETPARAM_THROTTLE_MS), and the p-lock
         * decision is made shim-side from the step held AT THE MOMENT OF THE
         * WRITE. Let go of the step within that window -- which is what
         * flick-and-lift does, the ordinary Elektron hand movement -- and the
         * pending write flushes with no step held and lands as an ordinary
         * track-value edit, on top of the lock that already landed. Measured:
         * releasing 0-5 frames after the last detent moved the base from
         * 0.2000 to 0.2400/0.2600/0.2800, while 15+ frames was clean.
         *
         * So a write still pending when the finger leaves the step is sent
         * HERE, as an explicit p-lock on the step it belonged to, and removed
         * from the queue. The UI knows both halves; the shim, by then, knows
         * neither.
         */
        if (s.heldStep >= 0) {
            for (const key in s.pendingWrite) {
                if (!s.heldValues[key]) continue;      /* not part of this lock */
                const fk = fullKey(key);
                const colon = fk.indexOf(":");
                if (colon > 0) {
                    setParam("lanes:plock_step",
                             fk.substring(0, colon) + " " + fk.substring(colon + 1) +
                             " " + s.heldStep + " " + s.pendingWrite[key]);
                }
                delete s.pendingWrite[key];
            }
        }
        s.heldStep = now;
        s.heldCursor = 0;
        /* The knob engine seeds ONCE per key and then walks its own state, so
         * a state seeded from step 5's lock would keep walking from it after
         * the finger moved to step 9 -- or came off entirely, editing the BASE
         * from a number that belonged to a step. Dropping the state is what
         * makes the next turn re-seed from whatever the cell shows then. Only
         * the keys that had a lock: everything else is already walking from
         * the base, and re-seeding those would throw away sub-step precision
         * mid-gesture. */
        s.stepRefusalChecked = false;
        for (const k in s.heldValues) delete s.knobStates[k];
        for (const k in s.heldValues) delete s.heldValues[k];
        if (s.heldDecOwned) { s.decorations = null; s.heldDecOwned = false; }
    }

    /*
     * A widget's EXTRA key the module declared live: a value with no cell that
     * the picture needs and that moves on its own (a meter, a playhead).
     * It is refreshed every tick like a live cell key. On the value rotation
     * (about one stop in twelve, so a few times a second) it would be a
     * slideshow, and the rotation stays what reads it when it is not live.
     */
    function liveExtraKeys(p) {
        if (!vizEnabled || !s.metaIndex) return [];
        const out = [];
        for (const k of vizExtraKeys()) {
            if (!k || p.keys.indexOf(k) >= 0) continue;   /* a cell key is moving()'s job */
            const m = s.metaIndex.getOrGuess(k);
            if (m && m.live === true) out.push(k);
        }
        return out;
    }

    function refreshModulatedValues(p) {
        const modKeys = [];
        for (const k of p.keys) {
            if (k && moving(k)) modKeys.push(k);
        }
        const liveExtras = liveExtraKeys(p);
        for (const k of liveExtras) modKeys.push(k);
        if (!modKeys.length) {
            /* Nothing modulated: drop stale dots rather than leave them frozen
             * on the arc after a routing is removed. */
            if (s.modCursor !== 0) s.modCursor = 0;
            for (const k in s.modValues) delete s.modValues[k];
            return;
        }
        const n = Math.min(MOD_FAST_READS_PER_TICK, modKeys.length);
        for (let i = 0; i < n; i++) {
            const key = modKeys[(s.modCursor + i) % modKeys.length];
            /* Deliberately NOT gated on settleUntil, unlike the value cursor.
             * That gate exists because a stale read of the BASE lands after a
             * turn and drags the knob backwards — a write-back race. There is
             * no such race here: the UI never writes the effective value, it
             * only displays it. Gating it meant the dot froze for the whole
             * time you were turning the knob, which is exactly when you most
             * want to see where modulation is putting the param. */
            /* The plain key answers with the BASE for a modulated target
             * (#276), so the driven value is asked for by name. Miss rule as
             * for `:base` above: "" is an unserved key, not a value — fall
             * back to the plain key rather than freeze the dot. */
            let v = getParam(fullKey(key) + ":effective");
            if (v === null || v === undefined || v === "") v = getParam(fullKey(key));
            if (v !== null && v !== undefined) s.modValues[key] = v;
        }
        s.modCursor = (s.modCursor + n) % modKeys.length;
        /* A key that stopped being modulated keeps no dot. */
        for (const k in s.modValues) {
            if (!moving(k) && liveExtras.indexOf(k) < 0) delete s.modValues[k];
        }
    }

    /* Does something other than the knob move this value -- a modulation
     * source or an automation lane? The MOTION question (base vs effective),
     * as opposed to which mark the cell wears. */
    function moving(k) { return !!(s.modCache[k] || s.autoCache[k]); }

    function setLayout(layout) { s.layout = layout; }
    function setReveal(on) { s.revealValues = !!on; }
    function setDecorations(d) { s.decorations = d || null; }

    /* Movy layout is a whole separate renderer (its own header and knob grid,
     * not a `layout` value render_page.mjs understands — see
     * render_page_movy.mjs). It used to refuse decorations and an embedding
     * `rect`, which made it the one layout a sequencer could not use — and it
     * is the layout the device actually draws, so "share the grid" meant
     * "share every grid except the real one".
     *
     * Both now work: `movyBandLayout` places the bands into a rect and lets a
     * caller take the body alone, and `drawKnobRow` reads per-slot
     * decorations. The default path — no rect, no bands — reproduces the
     * vertical rhythm table exactly and is pinned byte-identical by the render
     * snapshots. */
    /*
     * `footer` is [key, action] hint pairs, most important first, supplied by
     * the CALLER — the gestures belong to whoever owns the input mapping, same
     * reason the first-run hint panel's text does. Movy layout only: the
     * dial/bar grid has no footer band reserved and would draw over its last
     * label row.
     */
    /*
     * A knob page as five rows, in the page chrome every other kind wears.
     *
     * Nothing here is new geometry: MENU_LIST_* is the rect the menu, items and
     * section-picker pages already occupy, and MENU_FRAME_* is the bracket frame
     * already drawn around an un-entered one. Two lists in one rectangle that
     * were merely SIMILAR is the drift this file's drawPageChromeList comment
     * spends twenty lines on; a second rect for this layout would be that again.
     *
     * The BRACKETS are load-bearing rather than decorative: they are what says
     * this page is something you can go into, and they are the same mark a
     * divable cell and an un-entered menu wear.
     */
    /* `chrome` and `footerBand` are handed in by render() rather than rebuilt
     * here: they are what decides whether the caller keeps its own header, and
     * a second copy of that decision is the drift this file already argues
     * against twice above. */
    function drawKnobsAsList(ctx, title, footer, chrome, footerBand) {
        const mp = page();
        chrome(pageLabel(mp));
        const lf = listFrame(footer);
        const entered = menuEntered();
        drawPageChromeList(ctx, lf.list,
            knobListEntries(mp),
            entered ? knobRowIndex(mp) : -1,
            { editMode: entered && s.knobEditing, area: lf.area });
        if (!entered) {
            drawBrackets(ctx, lf.frame.x, lf.frame.y, lf.frame.w, lf.frame.h,
                         MENU_BRACKET_LEN);
        }
        footerBand();
    }

    /*
     * Where a list-shaped body ends -- the knob list, the section picker and
     * the items, preset and menu pages.
     *
     * Above the footer rule when there is a footer, and NEVER BELOW THE
     * CALLER'S RECT. Only the knob grid used to read `rect`; these five sized
     * themselves from the footer alone, so a tool that keeps its own bottom
     * band (and says so with `rect` plus `bands.footer: false`) had a preset
     * browser drawn straight over it, down to row 63. Without a rect nothing
     * changes, which is every full-screen caller.
     */
    function bodyBottom(footer) {
        const base = footer ? RULE_Y : 64;
        const fr = s.frameRect;
        if (!fr || !(fr.h > 0)) return base;
        return Math.min(base, (Number.isFinite(fr.y) ? fr.y : 0) + fr.h);
    }

    /*
     * WHERE A LIST-SHAPED BODY GOES, on all four sides.
     *
     * #652 clamped the bottom; the top, left and width were still the
     * full-screen constants, so a rect inset from the top or a side had the
     * list drawn over the caller's own chrome. The rule is the knob grid's
     * (movyBandLayout): WITH a rect the body is laid out inside it, under
     * whichever of the header and bank bar are drawn; WITHOUT one every band
     * keeps the position the vertical rhythm gives it. The constants are kept
     * as OFFSETS from that origin, so the no-rect case is the old numbers
     * exactly and the shadow UI -- which passes no rect -- is pixel-identical.
     */
    function listFrame(footer) {
        const fr = s.frameRect;
        const fullTop = BAND_H.header + BAND_H.bank;
        const reflow = !!(fr && fr.w > 0 && fr.h > 0);
        const ax = reflow && Number.isFinite(fr.x) ? fr.x : 0;
        const aw = reflow ? fr.w : SCREEN_WIDTH;
        const b = s.frameBands || {};
        const top = reflow
            ? (Number.isFinite(fr.y) ? fr.y : 0)
              + (b.header !== false ? BAND_H.header : 0)
              + (b.bank !== false ? BAND_H.bank : 0)
            : fullTop;
        const bottom = bodyBottom(footer);
        const frameY = top + (MENU_FRAME_Y - fullTop);
        const listY = top + (MENU_LIST_Y - fullTop);
        return {
            area: { x: ax, w: aw },
            frame: { x: ax + MENU_FRAME_X, y: frameY,
                     w: Math.max(0, aw - (SCREEN_WIDTH - MENU_FRAME_W)),
                     h: bottom - frameY - MENU_FRAME_BOTTOM_INSET },
            list: { x: ax + MENU_LIST_X, y: listY,
                    w: Math.max(0, aw - (SCREEN_WIDTH - MENU_LIST_W)),
                    h: bottom - listY },
        };
    }

    function render(ctx, { title, rect, footer, bands } = {}) {
        /* The frame this page was drawn into, remembered for renderOverlays.
         * A floating card is centred in it -- on the panel for the full-screen
         * host, and inside the embedded region for a tool that supplies a rect.
         * Kept here rather than passed to renderOverlays so an existing caller
         * needs no change. */
        s.frameRect = rect || null;
        s.frameBands = bands || null;
        /* LAYOUT_LIST is LAYOUT_MOVY with one page kind arranged differently, so
         * it takes the same branch: the header, bank bar, footer, section
         * picker, menu, items and preset pages are all literally the same draws.
         * Only the knob page forks, and only at the last step. */
        if (s.layout === LAYOUT_MOVY || s.layout === LAYOUT_LIST) {
            /*
             * THE CHROME, ONCE, FOR EVERY PAGE KIND.
             *
             * The header and bank bar were drawn by six separate branches —
             * menu, picker, items, preset, child, and the grid — each with its
             * own copy of the same two calls. That was survivable while the
             * only caller was our own full-screen host, and stopped being so
             * the moment a tool wanted to keep its OWN header: `bands` was
             * honoured by the knob grid alone, so a preset page embedded in
             * movy drew Schwung's header over movy's and its list into rows
             * movy had already used.
             *
             * A consumer asking for the body alone gets the body alone,
             * whatever kind of page it happens to be on.
             */
            const wantHeader = !bands || bands.header !== false;
            const wantBank   = !bands || bands.bank   !== false;
            const wantFooter = !bands || bands.footer !== false;
            const pageChrome = (right, inverted = false) => {
                if (wantHeader) drawHeaderMovy(ctx, title || "", right, inverted);
                if (wantBank) {
                    drawBankBar(ctx, s.pageIndex | 0, Math.max(1, s.pages.length), pageGroups());
                }
            };
            const footerBand = () => { if (footer && wantFooter) drawFooter(ctx, footer); };
            const drawGrid = () => {
            if (knobsAsList()) { drawKnobsAsList(ctx, title, footer, pageChrome, footerBand); return; }
            renderPageMovy(ctx, {
                page: page(), metaIndex: s.metaIndex, values: decoratedValues(),
                title: title || "", pageIndex: s.pageIndex, pageCount: s.pages.length,
                touched: s.hintLines ? -1 : s.touched,
                /* A custom UI page's body drawer — inert for every ordinary
                 * page. This layout is the one the device uses, so a page that
                 * drew correctly under the dial renderer and not here would be
                 * a page that works everywhere except on hardware. */
                drawCanvasPage: drawCanvasPageBody,
                /* Both undefined for the device's own full-screen draw, which
                 * is what keeps that path byte-identical. */
                rect, bands,
                /* A sequencer's per-slot parameter locks. Graphics stand down
                 * while these are live (see the `viz` argument below): a
                 * picture spanning four cells cannot say which of them is
                 * locked. */
                decorations: s.decorations,
                displayFor: formatValue
                    ? (key, raw, surface) => formatValue(fullKey(key), raw, surface)
                    : null,
                /* Every knob under a finger inverts its label, not just the one
                 * the header is following. */
                touchedSlots: s.hintLines ? [] : s.touchOrder,
                modulated: (key) => !!s.modCache[key],
                automated: (key) => !!s.autoCache[key],
                modValues: s.modValues,
                pageGroups: pageGroups(),
                pageLabel: pageLabel(),
                padIcon: padIconNote(),
                /* Graphics stand down while p-locks are live, the same rule the
                 * dial/bar branch has always applied: one picture replacing
                 * four cells cannot show which of the four is locked. Without
                 * this the lock marks would land on cells whose widget had been
                 * absorbed into a graphic. */
                viz: vizEnabled ? vizGroupsForDecorations() : [],
                /*
                 * The trigger button's press animation. Both of these have to
                 * come from here: the renderer is pure and reads the clock off
                 * `o`, so without them every button draws in its idle phase
                 * forever -- which is exactly what shipped, because the test
                 * handed the renderer both directly and so only ever proved
                 * the renderer, never the wiring.
                 */
                triggerFiredAt: s.triggerFiredAt,
                /*
                 * THE WIDGET ANIMATION STORE, and its absence is why none of
                 * them ever moved on hardware.
                 *
                 * `nowMs` alone is not enough: every animated widget guards on
                 * `anim && typeof nowMs === "number"`, so an undefined store
                 * silently draws the settled frame forever. createAnimState was
                 * written, exported, unit-tested and never CALLED — the switch
                 * fill, the waveform morph and the enum square's resize were all
                 * inert from the day they shipped.
                 *
                 * Exactly the failure the note above `triggerFiredAt` describes,
                 * one field away: the renderer tests hand these in directly, so
                 * they prove the renderer and never the wiring. The trigger
                 * flash had this bug, it was fixed, the note was written — and
                 * the animations that arrived later reproduced it.
                 *
                 * One store per controller, so a page change does not restart
                 * every transition and two slots do not share phase.
                 */
                anim: s.anim,
                nowMs: now(),
                footer,
            });
            };
            if (s.hintLines) {
                drawGrid();
                renderHint(ctx, { rect, lines: s.hintLines.lines, title: s.hintLines.title });
                return;
            }
            if (s.pickerOpen) {
                /*
                 * The section picker wears the PAGE chrome, not a chrome of its
                 * own. It used to draw its own taller header, so the one screen
                 * that is explicitly about navigating pages was the one screen
                 * that did not look like a page. Same header band, same bank
                 * bar, same list rect and same five rows as a menu page — the
                 * only difference is what the list holds.
                 */
                const lf = listFrame(footer);
                pageChrome("SECTIONS");
                drawPageChromeList(ctx, lf.list,
                    s.pickerEntries, s.pickerIndex, { area: lf.area });
                footerBand();
                return;
            }
            const mp = page();
            if (mp && mp.kind === PAGE_ITEMS) {
                /* A real list, so it draws like a menu page: same chrome, same
                 * five rows, same rect. Inert it highlights nothing — the page
                 * is something you can go INTO, not something you are in. */
                pageChrome(mp.name);
                const lf = listFrame(footer);
                const ist = itemsState(mp) || { list: [], cursor: 0, current: -1 };
                const entered = menuEntered();
                drawPageChromeList(ctx, lf.list,
                    ist.list.length
                        ? ist.list.map((it) => ({
                            name: it.label,
                            /* The one in force marks itself where a menu page
                             * puts a value, same as the module picker. */
                            value: it.index === ist.current ? "*" : "",
                          }))
                        : [{ name: "(none)", value: "" }],
                    entered ? ist.cursor : -1, { area: lf.area });
                if (!entered) {
                    drawBrackets(ctx, lf.frame.x, lf.frame.y, lf.frame.w, lf.frame.h,
                                 MENU_BRACKET_LEN);
                }
                footerBand();
                return;
            }
            if (mp && mp.kind === PAGE_PRESET) {
                /* Same chrome as a grid page — module name, page name, bank
                 * bar and footer all stay put, so the preset browser reads as
                 * one of this module's pages rather than as somewhere else.
                 * That is the whole point: it used to eject into the list
                 * editor, which looks nothing like this. */
                pageChrome(mp.name);
                const prect = listFrame(footer).frame;
                const pst = presetState(mp) || {};
                /*
                 * A MODULE-DRAWN BROWSER paints the body itself. It is handed
                 * the preset state as well as the values, because the thing it
                 * is browsing is not a parameter and no read would find it --
                 * "Fish, 2 of 12" lives in the controller, not on the wire.
                 */
                if (mp.canvas) {
                    drawCanvasPageBody(ctx, prect, mp.canvas, {
                        touched: s.touched,
                        preset: { name: pst.name, index: pst.index,
                                  count: pst.count, entered: menuEntered() },
                    });
                } else {
                    drawPresetBody(ctx, prect, {
                        name: pst.name, index: pst.index, count: pst.count,
                        entered: menuEntered(),
                    });
                }
                /* Inert: it wears the same brackets a divable cell and an
                 * un-entered menu wear, because it is the same offer. */
                if (!menuEntered()) {
                    drawBrackets(ctx, prect.x, prect.y, prect.w, prect.h,
                                 MENU_BRACKET_LEN);
                }
                footerBand();
                return;
            }
            if (mp && mp.kind === PAGE_MENU) {
                /* Same chrome as a grid page — the module name, the page name
                 * and the bank bar all stay put, so a menu reads as one of this
                 * module's pages rather than as somewhere else. header:false
                 * because that header is already drawn. */
                pageChrome(mp.name);
                const lf = listFrame(footer);
                const entered = menuEntered();
                /*
                 * ONE list rect for both states. Shrinking it to make room for
                 * the brackets cost a row (4 vs 5 everywhere else) and made the
                 * rows jump as you entered. Instead the list is inset far enough
                 * that the brackets sit OUTSIDE it: the top arm lands on row 8
                 * and the bottom on row 54, both clear of the row fills
                 * (9..53), and the side arms clear the text at x+2 and the
                 * right-aligned values at x+w-2.
                 */
                drawPageChromeList(ctx, lf.list,
                    (mp.entries || []).map((e) => ({ name: e.label, value: e.value })),
                    /* Inert: nothing is highlighted, because nothing is selected
                     * yet — the page is something you can go INTO, not something
                     * you are already in. */
                    entered ? menuIndex(mp) : -1, { area: lf.area });
                if (!entered) {
                    drawBrackets(ctx, lf.frame.x, lf.frame.y, lf.frame.w, lf.frame.h,
                                 MENU_BRACKET_LEN);
                }
                footerBand();
                return;
            }
            drawGrid();
            return;
        }

        if (s.hintLines) {
            renderPage(ctx, {
                page: page(), metaIndex: s.metaIndex, values: decoratedValues(),
                title: title || "", pageIndex: s.pageIndex, pageCount: s.pages.length,
                touched: -1, layout: s.layout, rect,
                drawCanvasPage: drawCanvasPageBody,
            });
            renderHint(ctx, { rect, lines: s.hintLines.lines, title: s.hintLines.title });
            return;
        }
        if (s.pickerOpen) {
            renderPicker(ctx, { rect, entries: s.pickerEntries, index: s.pickerIndex, title: "Sections" });
            return;
        }
        renderPage(ctx, {
            page: page(), metaIndex: s.metaIndex, values: decoratedValues(),
            title: title || "", pageIndex: s.pageIndex, pageCount: s.pages.length,
            touched: s.touched, decorations: s.decorations,
            layout: s.layout, revealValues: s.revealValues, rect,
            /* The dial layout has no automation mark of its own, so a lane
             * keeps wearing the modulation one there rather than none. */
            modulated: moving,
            /* The live values, so a module-supplied widget can draw what the
             * param is ACTUALLY doing rather than where its knob was left. */
            modValues: s.modValues,
            /* Section ids for the page rule, so it groups the way Shift+jog
             * navigates. Cached — it only changes when the page set does. */
            pageGroups: pageGroups(),
            /* A sequencer's parameter-lock decorations are per SLOT; a
             * graphic replacing several slots with one picture would hide
             * which of them is locked, so graphics stand down while
             * decorations are active. */
            viz: vizEnabled ? vizGroupsForDecorations() : [],
            /*
             * A CUSTOM UI PAGE's body drawer. Only a page carrying `canvas`
             * uses it, so this is inert for every ordinary page — and absent
             * when the host offers none, which is what makes a module's custom
             * page degrade to an empty body rather than to a broken screen.
             */
            drawCanvasPage: drawCanvasPageBody,
        });
    }

    /*
     * Draw a custom page's body, if the host can.
     *
     * The band comes from render_page (the area the eight cells would have
     * used), so the header, the touch strip and the footer are the host's own
     * and a module cannot paint over them.
     */
    /*
     * Draw a custom page's body, if the host can.
     *
     * The band comes from the caller (render_page's cell area, or the preset
     * page's own frame), so the header, the touch strip and the footer are the
     * host's own and a module cannot paint over them.
     */
    function drawCanvasPageBody(ctx, band, canvas, extra) {
        if (typeof io.drawCanvasPage !== "function") return;
        io.drawCanvasPage(ctx, band, canvas, {
            /*
             * MERGED, like a graphic gets — a custom page is redrawn every tick
             * precisely so it can show a live value move, and handing it the
             * base would make that impossible by construction.
             */
            values: liveValues(),
            /* The knob positions, for a page that wants to show both what is
             * set and what is sounding. Same split as a widget's baseValues. */
            base: s.values,
            metaIndex: s.metaIndex,
            keys: (page() || {}).keys || [],
            touched: extra && typeof extra.touched === "number" ? extra.touched : -1,
            /*
             * Browser state, when this page IS the level's preset browser.
             * Handed over because it is not a parameter: "Fish, 2 of 12" lives
             * in the controller and no read would find it. Null otherwise.
             */
            preset: (extra && extra.preset) || null,
            nowMs: now(),
        });
    }

    /*
     * Base values with any live/modulated ones merged over them.
     *
     * The same merge render_page_movy does for graphics, in ONE place so the
     * card and the renderers cannot disagree about what a value is. Returns the
     * base object untouched when nothing is live, so the common case allocates
     * nothing.
     */
    /*
     * THE VALUES A GRAPHIC DRAWS FROM WHILE A STEP IS HELD.
     *
     * Graphics no longer stand down (see vizGroupsForDecorations), and that is
     * only right if they show the STEP's values: a picture covering four cells
     * drawn from the track's values, under four bands reading the step's, is
     * two answers to one question with the picture being the wrong one. It is
     * also what the embed test caught -- a decoration stopped moving any pixel
     * the moment the graphic it was covered by stayed on screen.
     *
     * Decorations only. The modulated values are handed to the renderers
     * separately and have their own precedence there; folding those in here
     * too let the live value beat the decoration in the Movy layout, which is
     * the bug this comment exists to stop someone re-introducing.
     */
    function decoratedValues() {
        if (!s.decorations) return s.values;
        let out = null;
        const p = page();
        const keys = (p && p.keys) || [];
        for (let i = 0; i < keys.length; i++) {
            const d = s.decorations[i];
            if (!d || d.value === undefined || d.value === null) continue;
            if (!out) out = Object.assign({}, s.values);
            out[keys[i]] = d.value;
        }
        return out || s.values;
    }

    function liveValues() {
        for (const _k in s.modValues) return Object.assign({}, s.values, s.modValues);
        return s.values;
    }

    /** True when the page on screen is drawn by the module. */
    function onCanvasPage() {
        const p = page();
        return !!(p && p.canvas);
    }

    /*
     * A parameter's declared card drawer, or null.
     *
     * `card_script` is spelled like `canvas_script` — "file.js#exportName" —
     * because a module author already knows that spelling and a second grammar
     * for the same idea is a second thing to get wrong.
     */
    function cardSpec(meta) {
        if (!meta) return null;
        const spec = typeof meta.card_script === "string" ? meta.card_script.trim() : "";
        if (!spec) return null;
        const hash = spec.indexOf("#");
        return hash < 0
            ? { spec, path: spec, ref: "" }
            : { spec, path: spec.slice(0, hash), ref: spec.slice(hash + 1) };
    }

    /*
     * Load a declaring parameter's drawer, ONCE, off the draw path.
     *
     * Called from touch and from a turn -- the two events that can raise a card
     * -- and never from renderOverlays. Nothing module-side is resident while
     * the grid is up and the host loader has no cache of its own, so a load on
     * the draw path would evaluate the script on every frame of a knob turn.
     *
     * A null answer is CACHED. A missing file, a bad export or a host with no
     * loader must cost one attempt for the session, not one per touch.
     */
    function warmCard(slot) {
        if (!loadCard) return;
        const spec = cardSpec(metaAt(slot));
        if (!spec || Object.prototype.hasOwnProperty.call(s.cardFns, spec.spec)) return;
        let fn = null;
        try {
            fn = loadCard(spec.path, spec.ref);
        } catch (e) {
            fn = null;
        }
        s.cardFns[spec.spec] = typeof fn === "function" ? fn : null;
    }

    /** The loaded drawer for a param, or null. Never loads -- see warmCard. */
    function cardFnFor(meta) {
        const spec = cardSpec(meta);
        if (!spec) return null;
        const fn = s.cardFns[spec.spec];
        return typeof fn === "function" ? fn : null;
    }

    /*
     * WHAT render() DOES NOT DRAW, AND WHY IT CANNOT.
     *
     * render() paints a page into a rect the CALLER owns. Nothing in
     * src/shared/param_pages/ clears the screen -- grep it, there is not one
     * clear_screen in the whole library -- and that is the contract `rect` and
     * `bands` depend on: a consumer hosting a page inside its own chrome
     * (movy's header, a tool's status row) must get the body alone. See the
     * bands comment in render().
     *
     * The enum peek is the opposite kind of screen: FULL, over the top, on
     * purpose, because while you are turning a knob you are not reading the
     * rest of the grid. It therefore cannot live inside render() -- it would
     * ignore the caller's rect and blank a frame the caller composed -- and it
     * lived in the host binding instead, where the clear was available.
     *
     * That made it INVISIBLE TO EVERY OTHER CONSUMER. A module binding
     * page_controller from its own ui_chain.js calls render() and stops, which
     * is what every line of the library suggests is the whole draw; the
     * controller then tracks a peek on every enum detent that is never
     * painted, and applyInput dutifully routes Back to dismissPeek() to take
     * down a panel nobody can see. Silent, with no error, and not discoverable
     * from the API -- CW-78 and 6W6 both shipped that way, with a correct
     * integration in every other respect.
     *
     * So the obligation is a FUNCTION rather than a paragraph in a doc. A
     * caller that owns the frame calls render() then renderOverlays(), and a
     * caller embedding a page in its own chrome passes no clearScreen and
     * simply gets nothing -- a full-screen overlay is meaningless there.
     *
     * `ctx` is render()'s, plus `clearScreen`. Returns true when something was
     * drawn, so a caller that flushes conditionally can tell.
     */
    /*
     * GRAPHICS DO NOT STAND DOWN FOR A HELD STEP.
     *
     * They used to -- all of them -- on the argument written beside the old
     * call site: "a graphic replacing several slots with one picture would
     * hide which of them is locked". That reads plausibly and is not true.
     * `drawLabelCell` is OUTSIDE render_page_movy's `covered[col]` guard, so
     * every column draws its own label band whether or not a graphic covers
     * its knob area -- and the band is exactly where a lock shows: inverted,
     * carrying the locked value. A spanning graphic never hid the lock.
     *
     * What standing down DID hide was the module's own reading of the
     * parameter -- a meter, a filter curve, a face -- at the moment the user
     * is editing that parameter, replacing it with a generic dial. So the
     * picture stays, the band says which cells are locked, and a one-cell
     * widget draws the locked value itself (see liveValues).
     *
     * Kept as a named function rather than inlining `vizGroups()` at both call
     * sites, so the next person to wonder about this finds the reasoning where
     * the decision is, not in a commit message.
     */
    function vizGroupsForDecorations() {
        return vizGroups();
    }

    /*
     * THE LOCK MAP -- which of the sixteen steps carry a lock.
     *
     * A lock is invisible until you hold its step, so finding one you made
     * earlier meant holding all sixteen and watching for an inverted band, on
     * a page that might not be the page it lives on. The auditor called this
     * the thing that dominates everything else, and it is: locking is a
     * write-only medium without it, so you stop making locks you might want to
     * revise -- which is most of them.
     *
     * IT IS A PEEK, not a strip, because the screen has no room for a strip:
     * the header is the held-knob readout and the grid is eight cells. So it
     * appears in the one moment it is wanted and nothing is displaced --
     * while a step is held and NO knob is touched, which is the resting state
     * of "where are my locks" and the state in which the header has nothing
     * to say anyway. Touch a knob and it goes, because from then on you are
     * editing and the cells are the answer.
     *
     * One read per gesture, not per frame: the masks are fetched when the
     * held step changes and kept until it does again.
     */
    function lockMap() {
        /* A TOUCHED KNOB DOES NOT DISMISS IT. It did, on the reasoning that a
         * knob under a finger means you are editing rather than looking -- but
         * holding a step AND turning a knob IS the p-lock gesture, so that
         * rule hid the strip during the one action it exists to support. You
         * want to see which steps carry locks while you are putting one on a
         * step, not only in the moment before. */
        if (s.heldStep < 0) {
            /* THE CACHE ENDS WITH THE GESTURE, not with the step number.
             * Keyed on the step alone, holding the SAME step twice re-used the
             * first answer -- so a lock you had just made, on the step you made
             * it on, was the one lock the map could not show you. Which reads
             * as "the map does not see my lock" rather than as a stale read,
             * because every other step was right. */
            s.lockMapFor = -1;
            return null;
        }
        /* A TAP MUST NOT ASK. `held_step` goes live on the PRESS, because a
         * p-lock has to work faster than the tap threshold -- so acting on it
         * alone meant every step press fired this query, and that question
         * being converted into an edit is what took the step buttons away.
         * The shim publishes whether the press has become a HOLD, from the
         * same STEP_TAP_MS the tap/hold split uses; waiting for it also means
         * a tap costs NO IPC at all, which on this surface is the point (a
         * read is ~2.8 ms against a 1.68 ms whole-page render).
         *
         * A host that cannot answer (a module binding this controller from
         * its own ui_chain.js supplies no such io) keeps the old behaviour
         * rather than losing the map entirely. */
        if (!heldStepIsHoldOf()) return null;
        if (s.lockMapFor !== s.heldStep) {
            s.lockMapFor = s.heldStep;
            s.lockMap = null;
            const p = page();
            const keys = (p && p.keys) ? p.keys.filter(Boolean) : [];
            const fk = keys.length ? fullKey(keys[0]) : "";
            const colon = fk.indexOf(":");
            const target = colon > 0 ? fk.substring(0, colon) : "";
            /* The page's own parameters, so the map can say which locks are
             * editable from here and which are somewhere else in the slot. */
            setParam("lanes:step_locks_query", target + " " + keys.join(","));
            const raw = getParam("lanes:step_locks");
            /* The tri-state, as everywhere: a read that did not complete says
             * NOTHING about the clip, and drawing an empty map for it would
             * report "no locks anywhere" -- the most misleading answer this
             * panel could give. */
            if (raw === null || raw === undefined || raw === "") return null;
            const parts = String(raw).trim().split(/\s+/);
            const uni = Number(parts[0]), pag = Number(parts[1]);
            if (!isFinite(uni)) return null;
            s.lockMap = { union: uni | 0, page: isFinite(pag) ? (pag | 0) : 0 };
        }
        return s.lockMap;
    }

    /*
     * Sixteen cells across the width, one per step button: SOLID for a lock on
     * a parameter of this page, a single pixel for one elsewhere in the slot
     * -- "there is something here you cannot see from where you are" being the
     * half that is missing entirely -- and the held step framed, so the panel
     * also answers "which one am I on".
     */
    /*
     * It RISES OVER THE FOOTER and SLIDES, as every such band does: the motion
     * and the geometry are footer_panel.mjs, shared with the scene fader. The
     * header is the held-knob readout and the grid is eight cells; covering
     * either would take away what you are holding the step to see.
     */
    const LOCK_MAP_BLINK_MS = 620;

    function lockMapFrame() {
        const t = now();
        const f = s.lockMapPanel.update(t, lockMap());
        if (!f) return null;
        /* The blink is computed HERE rather than in the draw so the draw stays
         * a pure function of the frame it is handed -- the same reason the
         * slide's offset is. Duty is deliberately long-on: the outline is a
         * position marker first and an animation second, so it is present
         * more often than not. */
        const phase = (t % LOCK_MAP_BLINK_MS) / LOCK_MAP_BLINK_MS;
        return { map: f.payload, y: f.y, outline: phase < 0.65 };
    }

    function drawLockMap(ctx, frame) {
        const { map } = frame;
        const y = frame.y, h = FOOTER_PANEL_H, cell = 8;
        beginFooterPanel(ctx, y, SCREEN_WIDTH);
        for (let i = 0; i < 16; i++) {
            const x = i * cell;
            const onPage = (map.page >> i) & 1;
            const anywhere = (map.union >> i) & 1;
            if (onPage) ctx.fillRect(x + 1, y + 3, cell - 2, 5, 1);
            else if (anywhere) ctx.fillRect(x + 1, y + 5, cell - 2, 2, 1);
            if (i === s.heldStep && frame.outline) {
                /* The held step is framed rather than filled: filling it would
                 * be a seventeenth kind of mark meaning "here", competing with
                 * the two that mean "locked".
                 *
                 * AND IT FLASHES. A static frame is one more thing on a strip
                 * of sixteen small marks, and the eye does not find it; the
                 * one cell that is CHANGING is the one the eye goes to, which
                 * is exactly the job -- "this is the step you are editing".
                 * Blinking the mark instead would fight the two marks that
                 * mean "locked", so it is the OUTLINE that blinks and the
                 * marks that stay still. */
                ctx.fillRect(x, y + 2, cell - 1, 1, 1);
                ctx.fillRect(x, y + h - 1, cell - 1, 1, 1);
                ctx.fillRect(x, y + 2, 1, h - 2, 1);
                ctx.fillRect(x + cell - 2, y + 2, 1, h - 2, 1);
            }
        }
        return true;
    }

    function renderOverlays(ctx, { clearScreen } = {}) {
        const peek = enumPeek();
        if (!peek) {
            const r = drawDeclaredCard(ctx);
            /* Under the notice, over the card: a notice is a sentence about
             * what just happened and must not be covered by a legend. */
            const frame = lockMapFrame();
            const m = frame ? drawLockMap(ctx, frame) : false;
            drawNotice(ctx);
            return r || m;
        }
        /*
         * No clear, no overlay. Drawing the list into a frame we may not blank
         * would leave it interleaved with the grid underneath -- two screens at
         * once, which is worse than the one we have.
         */
        if (typeof clearScreen !== "function") return false;
        clearScreen();
        drawEnumList(ctx, {
            title: peek.title,
            /* Not "SELECT". Nothing is being selected -- the value is already
             * set -- and naming a gesture the screen does not have is how a
             * user learns to press a button that does nothing. */
            headerRight: "TURNING",
            options: peek.options,
            index: peek.index,
            /* Cursor and live value are the SAME here, unlike the picker where
             * the `*` marks what Back would return you to. */
            markIndex: peek.index,
            footer: [["TURN", "SET"]],
        });
        return true;
    }

    /*
     * THE CARD A MODULE DRAWS WHILE ITS KNOB IS TURNED.
     *
     * Same overlay slot as the peek and the opposite kind of screen: it FLOATS,
     * so the page stays readable around it. That is why it is not gated on
     * `clearScreen` the way the peek is -- it blanks only its own rect (see
     * param_card.mjs) and therefore draws correctly for an embedded consumer
     * that owns no frame at all.
     *
     * The peek wins when both could show. A card is an aid to reading one
     * value; the peek is the list of values you are moving between, and the
     * detent that raised it has already written.
     *
     * NO TIMER OF ITS OWN. `s.touched` is already "the knob being held, or the
     * one just turned": held sets turnClaimMs to 0 so it never expires, a
     * release clears it at once, and a turn no finger registered on expires
     * through TURN_CLAIM_MS. That is the law every other follow-the-knob
     * surface here obeys, and a second one would drift from it.
     */
    function drawDeclaredCard(ctx) {
        if (!ctx) return false;
        const slot = s.touched;
        if (slot === undefined || slot === null || slot < 0) return false;
        const meta = metaAt(slot);
        const draw = cardFnFor(meta);
        if (!draw) return false;
        const key = keyAt(slot);
        if (!key) return false;
        return drawParamCard(ctx, {
            meta,
            draw,
            /* Where the page actually is. Null for the full-screen host, which
             * param_card reads as the whole panel. */
            frame: s.frameRect || null,
            name: meta && (meta.name || meta.label) ? (meta.name || meta.label) : key,
            /* The SAME reading the header would show, through the one
             * formatter -- a card that spelled a value differently from the
             * strip above it would be a second formatter by another name. */
            value: knobRowValue(key),
            raw: s.values[key] === undefined ? null : s.values[key],
            /*
             * The whole page's values, so a card can read a sibling the way a
             * cell widget always could -- see param_card's note.
             *
             * LIVE VALUES MERGED OVER THE BASE, exactly as a graphic gets them.
             * A card is a picture of what a parameter MEANS, and for a param
             * something else is driving, what it means is what it is DOING --
             * not where its knob was left. `raw` stays the base, because that
             * is the number the turn is editing.
             */
            values: liveValues(),
            nowMs: now(),
            /*
             * ONE STRIKE. A drawer that threw is retired for the session rather
             * than re-entered up to sixty times a second, and the parameter
             * falls back to the ordinary page -- which is what a host too old
             * to know the field shows anyway, so the degraded state is one we
             * already ship.
             */
            onError: () => {
                const spec = cardSpec(meta);
                if (spec) s.cardFns[spec.spec] = null;
            },
        });
    }

    let vizCache = null;
    function vizGroups() {
        const p = page();
        if (!pageHasKnobs(p) || !s.metaIndex) return [];
        /*
         * THE FOCUSED CHILD IS PART OF THE KEY.
         *
         * A group's `extraKeys` are resolved from metadata, and on a child
         * level that metadata is an ALIAS that moves with the focused instance
         * -- `filepath_param` goes from p01_sample_path to p05_sample_path.
         * Keyed on fingerprint and page alone, neither of which changes when
         * the pad does, the cache kept handing back a group naming the
         * PREVIOUS pad's file: the rotation went on reading pad 1 while pad 5
         * was on screen, and only a page change busted it. Reported from the
         * device as the waveform updating only after jogging away and back.
         */
        const childAt = p.childLevel ? childIndexFor(p.level) : -1;
        /* AND THE WIDGET GENERATION. A module-supplied widget registers when
         * its canvas.js loads, which is AFTER the first resolve of the page it
         * belongs to -- so without this the page keeps being handed the
         * pre-registration groups and the widget never appears. Same shape as
         * the child-level alias bug above: a cache key that omits something the
         * result depends on. */
        const cacheKey = `${s.fingerprint}#${s.pageIndex}#${childAt}#${widgetsGeneration()}`;
        if (vizCache && vizCache.key === cacheKey) return vizCache.groups;
        const { groups } = resolveViz({ keys: p.keys, metaIndex: s.metaIndex, overrides: vizOverrides });
        vizCache = { key: cacheKey, groups };
        return groups;
    }

    /**
     * Keys a graphic on this page needs but the page does not carry.
     *
     * Read off the same cache vizGroups() fills, so asking every tick costs a
     * lookup rather than a re-detect.
     */
    /**
     * Is this key a cell of a graphic that spans more than one cell?
     *
     * The question the peek asks: "is what the user can already see too small
     * to read". Span, not kind — a one-cell sample cell is as cramped as a
     * one-cell enum, and a three-cell one is not.
     */
    function drawnWide(key) {
        for (const g of vizGroups()) {
            if (g.slotSpan > 1 && Array.isArray(g.keys) && g.keys.indexOf(key) >= 0) return true;
        }
        return false;
    }

    /*
     * A SWITCH ALREADY SHOWS ITS WHOLE VOCABULARY, so it must not peek.
     *
     * The peek exists because a 30px cell cannot show a list. A switch has two
     * options and draws BOTH of them — the track is one state and its inversion
     * is the other, which is the entire reason drawSwitch was chosen over a
     * two-item enum square. Covering the screen with a list of Off/On to
     * describe a widget whose current and alternate values are both already on
     * the cell replaces something legible with something no more informative,
     * and hides the rest of the row to do it.
     *
     * It is also the widget most likely to be flipped repeatedly, so it is the
     * one where a full-screen panel on every detent costs most. Reported from
     * the device.
     *
     * Distinct from `drawnWide`, and deliberately a separate predicate: that
     * one is about a graphic having enough ROOM, this one is about the graphic
     * already being the list. A switch is one cell wide and would pass the
     * width test.
     */
    /* Is a finger on the knob that addresses `key` on this page? */
    function keyUnderFinger(key) {
        for (const slot of s.touchOrder) if (keyAt(slot) === key) return true;
        return false;
    }

    function drawnAsSwitch(key) {
        for (const g of vizGroups()) {
            if (g.kind === VIZ_SWITCH && Array.isArray(g.keys) && g.keys.indexOf(key) >= 0) return true;
        }
        return false;
    }

    /*
     * A BIG CELL ALREADY SHOWS THE OPTION, so it must not peek either.
     *
     * `display: "big"` draws an enum's option in the big face, and only when
     * every option FITS (bigCellFits) -- so the cell is legible by
     * construction, which is the list-layout case again. Movy could decline
     * through io.allowEnumPeek, but that hook is the HOST's; a module that
     * declares `display: "big"` has no hook, and got the panel over its own
     * readout on every turn.
     *
     * Asks the renderer's own widget choice, not the declaration: one that
     * does not fit falls back to the enum square, which still wants the peek.
     * Movy only -- the dial renderer does not draw declared big cells.
     */
    function drawnBig(meta) {
        return s.layout === LAYOUT_MOVY && widgetKindFor(meta) === WIDGET_BIGNUM;
    }

    /**
     * The key this SLOT opens when its own cell has no door — see
     * vizDiveTarget. Null for every ordinary cell, including one that opens
     * itself.
     *
     * A slot accessor rather than a key one because both callers hold a slot
     * (the click and the footer hint, which keys off `state.touched`), and
     * because the answer is a property of the PAGE's layout: the same
     * parameter on a page where it is not seated next to the cursor is not a
     * door at all.
     */
    function diveTargetAt(slot) {
        const key = keyAt(slot);
        if (!key || !s.metaIndex) return null;
        return vizDiveTarget(vizGroups(), key, s.metaIndex);
    }

    function vizExtraKeys() {
        const out = [];
        for (const g of vizGroups()) {
            if (!Array.isArray(g.extraKeys)) continue;
            for (const k of g.extraKeys) if (k && out.indexOf(k) < 0) out.push(k);
        }
        return out;
    }

    /** Read the current page aloud — the gesture that replaces a glance. */
    function announceContents() {
        announce(announcePageContents(page(), s.metaIndex, s.values, s.decorations));
    }

    let groupCache = null;
    function pageGroups() {
        if (groupCache && groupCache.fp === s.fingerprint) return groupCache.groups;
        const groups = s.pages.map((p) => (p.level === null || p.level === undefined) ? p.kind : p.level);
        groupCache = { fp: s.fingerprint, groups };
        return groups;
    }

    function announcePageChange() {
        announce(announcePage(page(), s.pageIndex, s.pages.length, pageLabel()));
    }

    /**
     * THE PAGE AS DATA, for a consumer that draws it itself.
     *
     * The third way to use this library. A module with no UI takes the whole
     * stack and gets the grid; a tool that wants our drawing under its own
     * chrome takes `render` with a rect; and a tool with its own look — a
     * sequencer showing these params in its own style, next to its own
     * transport — takes THIS, and draws nothing of ours.
     *
     * Everything above the pixels is still shared: the level walk, the
     * metadata, the viz resolution, the staggered read cursor, the write and
     * announce throttles, the contract tri-state and the placeholder retry. The
     * renderer is the one layer where two projects diverging is harmless, and
     * the derivation is the layer where it is not — schwung and movy
     * independently found and fixed the same osirus "(loading)" bug because the
     * derivation lived twice. See
     * docs/plans/2026-08-28-param-pages-embeddable.md.
     *
     * NO DEVICE READ HAPPENS HERE, for the same reason it does not happen in a
     * draw: values come out of `s.values`, filled by the read cursor. A param
     * read is ~2.8 ms against a 1.68 ms whole-page render, so a consumer
     * calling this every frame must not be paying IPC for it.
     *
     * `unresolved` is the tri-state, propagated rather than flattened: a failed
     * `ui_hierarchy` read must not reach a consumer as "this module has no
     * params". A caller seeing `unresolved: true` should hold its previous
     * frame, exactly as our own host does.
     *
     * @param {object} [o]
     * @param {string} [o.title]   left side of the header, as passed to render
     * @param {Array}  [o.footer]  [key, action] hint pairs — echoed back, since
     *                             the gestures belong to whoever owns the input
     *                             mapping, not to this library
     */
    function describePage(o = {}) {
        const p = page();
        const header = movyHeaderFor({
            page: p, metaIndex: s.metaIndex, values: s.values,
            touched: s.touched, title: o.title || "", pageLabel: pageLabel(),
            displayFor: formatValue
                ? (key, raw, surface) => formatValue(fullKey(key), raw, surface)
                : null,
        });

        const vm = {
            header,
            bank: {
                index: s.pageIndex,
                count: s.pages.length,
                /* Section ids per page: pages sharing an id draw flush, so the
                 * bar shows what Shift+jog steps through. */
                groups: pageGroups(),
            },
            footer: o.footer || null,
            page: p ? { name: p.name, kind: p.kind, level: p.level,
                        childLevel: p.childLevel || null,
                        childIndex: p.childLevel ? childIndexFor(p.level) : -1 } : null,
            cells: [],
            viz: [],
            /* A failed contract read is not a statement about the module. */
            unresolved: s.contractUnresolved,
        };
        if (!p || p.kind !== PAGE_KNOBS || !Array.isArray(p.keys)) return vm;

        /* Which cells a graphic spans. A property of the PAGE, not of any
         * param, which is why it is not part of widgetKindFor — a consumer that
         * draws its own graphics can ignore `covered` and read `viz` instead. */
        const groups = vizEnabled ? vizGroups() : [];
        vm.viz = groups;
        const covered = new Array(p.keys.length).fill(false);
        for (const g of groups) {
            if (!g || typeof g.slotStart !== "number") continue;
            for (let i = g.slotStart; i < g.slotStart + g.slotSpan && i < covered.length; i++) {
                covered[i] = true;
            }
        }

        for (let slot = 0; slot < p.keys.length; slot++) {
            const key = p.keys[slot];
            if (!key) { vm.cells.push(null); continue; }
            const meta = s.metaIndex ? s.metaIndex.getOrGuess(key) : null;
            const raw = s.values[key] === undefined ? null : s.values[key];
            const dec = s.decorations ? s.decorations[slot] : null;
            /* The cell form and the header form are different readings on
             * purpose — a 30px label band and a strip with room. Same split
             * `short_options` makes for enums. */
            const cellV = formatValue ? formatValue(fullKey(key), raw, "cell") : null;
            const headV = formatValue ? formatValue(fullKey(key), raw, "header") : null;
            vm.cells.push({
                slot,
                key,
                fullKey: fullKey(key),
                /* The five-character mnemonic is a property of a 32px cell. A
                 * consumer with a wider cell wants `name`. */
                label: labelForCell(meta && (meta.label || meta.key) || key),
                name: (meta && (meta.label || meta.key)) || key,
                value: (cellV === null || cellV === undefined)
                    ? displayValue(raw, meta) : String(cellV),
                headerValue: (headV === null || headV === undefined)
                    ? displayValue(raw, meta) : String(headV),
                raw,
                normalized: normalizedOf(meta, raw),
                widget: widgetKindFor(meta),
                kind: meta ? meta.kind : null,
                options: (meta && meta.options) || null,
                /* The abbreviated option set is deliberately NOT republished
                 * here. It belongs to the three-character enum square and
                 * nothing else — pinned by test_knobs_list_layout.sh, which
                 * argues that the moment it is consulted outside that widget,
                 * the long form stops being what every roomy surface shows. A
                 * consumer that really is drawing a square can reach it through
                 * `metaIndex`; the view model publishes the roomy reading. */
                enumIndex: meta && meta.kind === KIND_ENUM ? enumIndexOf(meta, raw) : -1,
                unit: (meta && meta.unit) || null,
                readOnly: !!(meta && meta.readOnly),
                writeOnly: !!(meta && meta.writeOnly),
                turnable: isTurnable(meta),
                /* Divability is a FOOTER fact on our grid, not a mark on the
                 * cell — a consumer is free to mark it, but should know that
                 * most divable cells wear nothing here. */
                divable: !!(meta && meta.divable),
                modulated: !!s.modCache[key],
                automated: !!s.autoCache[key],
                touched: s.touchOrder ? s.touchOrder.indexOf(slot) >= 0 : s.touched === slot,
                /* A sequencer's parameter lock for this SLOT. */
                decoration: dec || null,
                locked: !!(dec && dec.locked),
                covered: covered[slot],
            });
        }
        return vm;
    }

    return {
        /* True when the module draws this page's body — the host redraws
         * every tick while it is up, so a custom page can animate. */
        onCanvasPage,
        load, reloadIfChanged, tick, refreshTrailing, revalue,
        describePage,
        /* For a selection made OUTSIDE the controller — the list editor drives
         * the same modules through its own preset browser and has the same
         * race. Books the settle; costs nothing until it comes due. */
        selectionChanged: armContractSettle,
        onJog, goToPage, restorePage, pageLabel, onKnobTurn, onKnobTouch, onClick, takePending, commitEnum, commitValue,
        enumPeek,
        dismissPeek,
        /* The resolved graphics for the current page. Exposed so the host can
         * advance a sample's peak-envelope job from its TICK without planning
         * a second time -- the result is cached per fingerprint+page, so
         * asking every tick is free. */
        vizGroups,
        openPicker, closePicker, pickerSelect, showHint, dismissHint,
        menuEntry, menuIndex: () => menuIndex(page()),
        menuEntered, enterMenu, exitMenu, clearTouch,
        /* IS THIS PAGE A DOOR — one definition, exported because page_input.mjs
         * needs the same answer to route a plain click.
         *
         * It used to keep its own copy, spelled as a literal list of kinds
         * ("menu" || "preset" || "items"). When PAGE_KNOBS became a door in the
         * list layout that copy was not updated, so clicking a knobs-as-list
         * page fell through to the no-knob-held branch and opened the SECTION
         * PICKER instead of entering the list — the page was unusable, and
         * nothing failed. Ask the controller; do not restate the kinds. */
        isDoor: (p) => isDoor(p === undefined ? page() : p),
        /* The knob page as rows (LAYOUT_LIST). Read-only views, for the host's
         * footer hints and for tests — the rows carry the knob SLOT each came
         * from, which is what every edit is dispatched through. */
        knobRows: () => knobRows(),
        knobRowIndex: () => knobRowIndex(),
        knobListEntries: () => knobListEntries(),
        get knobEditing() { return s.knobEditing; },
        get pickerOpen() { return s.pickerOpen; },
        get pickerEntries() { return s.pickerEntries; },
        get pickerIndex() { return s.pickerIndex; },
        setLayout, setReveal, setDecorations, render, renderOverlays,
        announceContents,
        get state() { return s; },
        /* What the header minimap will light, so a test can assert on the
         * ICON rather than on a field near it: asserting on state.focusedVoice
         * passed while the icon was indexing the voice array with a token. */
        get padIcon() { return padIconNote(); },
        get page() { return page(); },
        get pages() { return s.pages; },
        get pageIndex() { return s.pageIndex; },
        /** The loaded preset's name, once the cursor has read it. */
        get presetName() { return s.presetName; },
        /** This key's modulation flag as of the last time the cursor reached
         *  it. Read-only view of the cache the renderer uses — the injected
         *  isModulated is deliberately NOT called during a draw. */
        isModulatedCached: (key) => !!s.modCache[key],
        /** Same, for the injected isAutomated. */
        isAutomatedCached: (key) => !!s.autoCache[key],
        /** The decorations in force -- a caller's own, or the step-held locks
         *  this builds while a step is down. Read-only view, for the host's
         *  screen reader and for tests: what the cells are showing is the only
         *  honest assertion about a gesture whose whole purpose is display. */
        get decorations() { return s.decorations; },
        /** The step button under the finger, or -1. */
        get heldStep() { return s.heldStep; },
        /** Which instance of `level` is focused, zero-based. The editor
         *  hand-off needs it: without it the editor re-asks which child,
         *  when the grid already knows. */
        childIndexOf: (level) => childIndexFor(level),
        /** The declared live-press param, or null -- the host forwards pads
         *  to the grid only while this is non-null. */
        livePressParam,
        /** Report a physical pad press to the module. See livePressParam. */
        vouchLivePress,
        /** Copy (CC 60) / Delete (CC 119) / Undo (CC 56) -- the instance
         *  copy/clear gesture. See onEditCc. */
        onEditCc,
        get editGesture() { return s.editGesture; },
        get metaIndex() { return s.metaIndex; },
        /** True while `<prefix>:ui_hierarchy` could not be READ. The page set,
         *  if any, is the previous one — nothing here was planned from the
         *  failure. */
        get contractUnresolved() { return s.contractUnresolved; },
        get triggerFiredAt() { return s.triggerFiredAt; },
        keyAt, metaAt, diveTargetAt,
        jumpIndex: () => jumpIndex(s.pages),
        groupIndex: () => groupIndex(s.pages),
    };
}

function parse(raw) {
    if (!raw) return null;
    try { return JSON.parse(raw); } catch { return null; }
}
