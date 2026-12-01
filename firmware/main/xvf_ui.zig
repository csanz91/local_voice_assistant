//! LED ring UI for the XVF3800 — invocation-state feedback + direction of arrival.
//!
//! The ring makes the invocation state legible at a glance, across a room:
//!   IDLE     — waiting for the wake word: a slow dim teal breath ("armed")
//!   WAKING   — wake word heard, session connecting: a blue pixel orbiting
//!   ACTIVE   — agent listening: the WHOLE ring solid green, opened by a bright
//!              flash; while you talk a brighter beam points at you (DoA)
//!   THINKING — agent working on a reply: two cyan comets spinning
//!   SPEAKING — agent talking: the whole ring breathing violet
//!   ENDED    — session hung up (or failed to open): red ring, fading out
//!
//! The state is set by app.zig's main loop (setState). During ACTIVE the beam
//! direction is locked for the duration of an utterance (approximated from the
//! mic's own voice level) so it doesn't wander. Muting turns the ring off.

const std = @import("std");
const c = @import("csdk.zig");
const xvf = @import("xvf_dfu.zig");
const mic = @import("mic_src.zig");

const log = std.log.scoped(.xvf_ui);

pub const State = enum(u8) { idle, waking, active, usb, thinking, speaking, ended };

var ui_state = std.atomic.Value(u8).init(@intFromEnum(State.idle));

/// Set the invocation state shown on the ring. Called from app.zig.
pub fn setState(s: State) void {
    ui_state.store(@intFromEnum(s), .release);
}

fn currentState() State {
    return @enumFromInt(ui_state.load(.acquire));
}

/// The XVF LED ring takes colour bytes in BGR order (calibrated on hardware:
/// byte0=blue, byte1=green, byte2=red). Author colours as rgb() and the swap
/// lives here only.
fn rgb(r: u8, g: u8, b: u8) [3]u8 {
    return .{ b, g, r };
}

const OFF = [3]u8{ 0, 0, 0 };
const LISTEN = rgb(0, 45, 10); // ACTIVE: whole ring green — "your turn, I'm listening"
const LISTEN_FLASH = rgb(30, 160, 40); // first frames of ACTIVE: "connected, go ahead"
const BEAM = rgb(40, 170, 50); // ACTIVE + you talking: bright pointer at the talker
const HALO = rgb(0, 90, 22); // its two neighbours
const THINK = rgb(0, 80, 110); // THINKING comet heads (cyan)
const THINK_TAIL = rgb(0, 14, 20);
const SPEAK_MIN: u32 = 14; // SPEAKING violet breath floor / peak (red channel;
const SPEAK_MAX: u32 = 90; // blue runs 1.6x) — never dark while it talks
const ENDED = rgb(120, 6, 0); // hang-up: red, held then faded
const ENDED_HOLD: u32 = 8; // ~0.65s solid
const ENDED_FADE: u32 = 14; // ~1.1s fade to off
const FLASH_FRAMES: u32 = 5; // ~0.4s ACTIVE entry flash
const USB_BEAM = rgb(90, 55, 0); // USB: same beam, amber — the PC has the mic
const USB_HALO = rgb(18, 11, 0);
const USB_HELD = rgb(6, 4, 0);

const VOICE_ON: u32 = 6000; // start-of-utterance level (hysteresis)
const VOICE_OFF: u32 = 3000; // end-of-utterance level
const DIR_OFFSET: u8 = 6; // physical LED-0 vs azimuth-0 alignment (+180°)

const BREATH_PERIOD: u32 = 40; // ~3.2s at 80ms/frame

// A hung XVF answers nothing, so each 80ms frame stalls on the I2C timeout and
// the task watchdog (5s) reboots the device mid-session. The ring is the least
// critical consumer of the bus: it steps aside and lets the session live on.
const DEGRADED_AFTER: u32 = 12;
const DEGRADED_DELAY: u32 = 2000;

fn ring(idx: u8, center: [3]u8, halo: [3]u8) void {
    ringOn(OFF, idx, center, halo);
}

/// A beam at `idx` (+ halo neighbours) painted over a solid background.
fn ringOn(bg: [3]u8, idx: u8, center: [3]u8, halo: [3]u8) void {
    var pix = [_][3]u8{bg} ** 12;
    pix[idx] = center;
    if (center[0] != halo[0] or center[1] != halo[1] or center[2] != halo[2]) {
        pix[(idx + 1) % 12] = halo;
        pix[(idx + 11) % 12] = halo;
    }
    xvf.setLeds(pix);
}

/// Triangle wave 2..14 over BREATH_PERIOD frames (no float — Xtensa runtime
/// lacks the 128-bit division std.math float formatting pulls in).
fn breath(frame: u32) u8 {
    const half = BREATH_PERIOD / 2;
    const p = frame % BREATH_PERIOD;
    const tri = if (p < half) p else BREATH_PERIOD - p; // 0..half..0
    return @intCast(2 + tri * 12 / half);
}

/// IDLE: whole ring breathing a dim teal — clearly "standby", not the bright beam.
fn renderIdle(frame: u32) void {
    const b = breath(frame);
    xvf.setLeds(.{rgb(0, b, b / 2)} ** 12);
}

/// WAKING: one blue pixel orbiting with a dim trail — "heard you, connecting".
fn renderWaking(frame: u32) void {
    const idx: u8 = @intCast((frame / 2) % 12); // ~2s per revolution
    var pix = [_][3]u8{OFF} ** 12;
    pix[idx] = rgb(10, 40, 90); // bright blue head
    pix[(idx + 11) % 12] = rgb(2, 10, 22); // trailing dim
    xvf.setLeds(pix);
}

/// Scale every channel by num/den (integer only — see breath()).
fn scale(col: [3]u8, num: u32, den: u32) [3]u8 {
    return .{
        @intCast(@as(u32, col[0]) * num / den),
        @intCast(@as(u32, col[1]) * num / den),
        @intCast(@as(u32, col[2]) * num / den),
    };
}

/// Locks the DoA direction at the start of each user utterance; true while
/// the user is talking. `last`/`talking` persist across frames via the caller.
fn trackTalker(last: *u8, talking: *bool) bool {
    const lvl = mic.level();
    if (!talking.* and lvl > VOICE_ON) {
        talking.* = true;
        if (xvf.readBeamLed()) |idx| last.* = (idx + DIR_OFFSET) % 12; // lock at utterance start
    } else if (talking.* and lvl < VOICE_OFF) {
        talking.* = false;
    }
    return talking.*;
}

/// ACTIVE: agent listening. The whole ring is green so it reads from across
/// the room; a bright flash marks the moment it starts listening, and a
/// brighter beam points at you while you talk.
fn renderListening(age: u32, last: *u8, talking: *bool) void {
    const user_talking = trackTalker(last, talking);
    if (age < FLASH_FRAMES) {
        xvf.setLeds(.{scale(LISTEN_FLASH, FLASH_FRAMES - age, FLASH_FRAMES)} ** 12);
    } else if (user_talking) {
        ringOn(LISTEN, last.*, BEAM, HALO);
    } else {
        xvf.setLeds(.{LISTEN} ** 12);
    }
}

/// THINKING: two cyan comets on opposite sides, spinning — "working on it".
fn renderThinking(frame: u32) void {
    const idx: u8 = @intCast(frame % 12); // ~1s per revolution, faster than WAKING
    var pix = [_][3]u8{OFF} ** 12;
    for ([_]u8{ idx, (idx + 6) % 12 }) |head| {
        pix[head] = THINK;
        pix[(head + 11) % 12] = THINK_TAIL;
    }
    xvf.setLeds(pix);
}

/// SPEAKING: the whole ring breathing violet, ~1.3s period, never dark.
fn renderSpeaking(age: u32) void {
    const period: u32 = 16;
    const half = period / 2;
    const p = age % period;
    const tri = if (p < half) p else period - p; // 0..half..0
    const r = SPEAK_MIN + tri * (SPEAK_MAX - SPEAK_MIN) / half;
    xvf.setLeds(.{rgb(@intCast(r), 0, @intCast(@min(255, r * 8 / 5)))} ** 12);
}

/// ENDED: red ring held briefly, then faded to off — "hung up". Stays off
/// until app.zig re-arms IDLE after the teardown.
fn renderEnded(age: u32) void {
    if (age < ENDED_HOLD) {
        xvf.setLeds(.{ENDED} ** 12);
    } else if (age < ENDED_HOLD + ENDED_FADE) {
        xvf.setLeds(.{scale(ENDED, ENDED_HOLD + ENDED_FADE - age, ENDED_FADE)} ** 12);
    } else {
        xvf.setLeds(.{OFF} ** 12);
    }
}

/// USB: amber DoA beam — the PC has the mic.
fn renderUsb(last: *u8, talking: *bool) void {
    if (trackTalker(last, talking)) {
        ring(last.*, USB_BEAM, USB_HALO);
    } else {
        ring(last.*, USB_HELD, USB_HELD);
    }
}

fn uiTask(_: ?*anyopaque) callconv(.c) void {
    var last: u8 = 0; // locked beam direction (ACTIVE/USB)
    var talking = false; // the USER is talking (mic level hysteresis)
    var frame: u32 = 0;
    var shown: State = .idle; // state being rendered, and the frame it began,
    var entered: u32 = 0; // so entry flashes and fades run from their start
    var was_muted: ?bool = null;
    var degraded = false;
    while (true) : (frame +%= 1) {
        if (xvf.consecutiveFailures() >= DEGRADED_AFTER) {
            if (!degraded) {
                degraded = true;
                log.warn("XVF not answering on I2C — ring paused, probing every {d}ms", .{DEGRADED_DELAY});
            }
            c.vTaskDelay(DEGRADED_DELAY);
            _ = xvf.readMuted(); // lone recovery probe; clears the counter when the XVF returns
            continue;
        }
        if (degraded) {
            degraded = false;
            log.info("XVF answering again — ring resumed", .{});
        }
        const muted = xvf.readMuted();
        mic.setMuted(muted); // GPIO30 mute doesn't silence our ASR beam — do it in software
        if (was_muted == null or was_muted.? != muted) {
            was_muted = muted;
            // Telemetry: a muted XVF streams all-zero I2S — indistinguishable
            // from a dead channel without this line (cost us a 12-minute hunt).
            log.info("mute: {s}", .{if (muted) "on" else "off"});
        }

        var state = currentState();
        // IDLE is re-armed right after the teardown: let the hang-up fade
        // finish first. Anything else (a new wake, USB) cuts it short.
        if (state == .idle and shown == .ended and frame -% entered < ENDED_HOLD + ENDED_FADE) state = .ended;
        if (state != shown) {
            // Listening right after the agent spoke is a turn change, not a
            // new session: skip the entry flash there.
            const turn = state == .active and (shown == .speaking or shown == .thinking);
            log.info("ring: {s} -> {s}", .{ @tagName(shown), @tagName(state) });
            shown = state;
            entered = if (turn) frame -% FLASH_FRAMES else frame;
        }
        const age = frame -% entered;
        if (muted) {
            xvf.setLeds(.{OFF} ** 12);
            talking = false;
        } else switch (state) {
            .idle => {
                renderIdle(frame);
                talking = false;
            },
            .waking => {
                renderWaking(frame);
                talking = false;
            },
            .thinking => renderThinking(frame),
            .speaking => renderSpeaking(age),
            .active => renderListening(age, &last, &talking),
            .usb => renderUsb(&last, &talking),
            .ended => {
                renderEnded(age);
                talking = false;
            },
        }
        if (frame % 750 == 0) log.info("stack_free_min={d}B", .{c.uxTaskGetStackHighWaterMark(null)});
        c.vTaskDelay(80);
    }
}

/// Start the LED UI task. Call after the XVF is up (post ensureMaster).
//
// The stack lives in PSRAM, not internal RAM. It overflowed at 2960/3072 while
// starting a recording, smashed the neighbouring TCB and took the unit down
// with a DoubleException — but simply enlarging it in internal RAM split the
// contiguous block a LiveKit session needs, and sessions began failing with
// memory to spare. In PSRAM it costs internal RAM nothing and can be generous.
// Safe here: this task only talks I2C and paints LEDs, never runs with the
// flash cache disabled. stack_free_min below reports the real margin.
pub fn start() void {
    _ = c.xTaskCreatePinnedToCoreWithCaps(uiTask, "xvf_ui", 8192, null, 3, null, 0, c.MALLOC_CAP_SPIRAM | c.MALLOC_CAP_8BIT);
}
