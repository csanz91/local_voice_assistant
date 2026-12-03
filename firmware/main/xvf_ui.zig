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
//!   USB      — PC owns the mic: amber DoA beam
//!
//! The state is set by app.zig's main loop (setState). During ACTIVE and USB
//! the beam direction is locked for the duration of an utterance (approximated
//! from the mic's own voice level) so it doesn't wander. Muting turns the ring off.

const std = @import("std");
const c = @import("csdk.zig");
const xvf = @import("xvf_dfu.zig");
const mic = @import("mic_src.zig");
const ui_core = @import("core/ui_core.zig");

const log = std.log.scoped(.xvf_ui);

pub const State = ui_core.State;

var state_mailbox = ui_core.StateMailbox{};

/// Set the invocation state shown on the ring. Called from app.zig / usb_mic.zig.
pub fn setState(s: State) void {
    state_mailbox.set(s);
}

const rgb = ui_core.rgb;
const OFF = ui_core.OFF;
const LISTEN = ui_core.LISTEN;
const FLASH_FRAMES = ui_core.FLASH_FRAMES;

const BEAM = rgb(40, 170, 50); // ACTIVE + you talking: bright pointer at the talker
const HALO = rgb(0, 90, 22); // its two neighbours
const THINK = rgb(0, 80, 110); // THINKING comet heads (cyan)
const THINK_TAIL = rgb(0, 14, 20);
const SPEAK_MIN: u32 = 14; // SPEAKING violet breath floor / peak (red channel;
const SPEAK_MAX: u32 = 90; // blue runs 1.6x) — never dark while it talks
const USB_BEAM = rgb(90, 55, 0); // USB: same beam, amber — the PC has the mic
const USB_HALO = rgb(18, 11, 0);
const USB_HELD = rgb(6, 4, 0);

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

/// IDLE: whole ring breathing a dim teal — clearly "standby", not the bright beam.
fn renderIdle(frame: u32) void {
    const b: u8 = @intCast(ui_core.triangleWave(frame, BREATH_PERIOD, 2, 14));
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

/// Locks the DoA direction at the start of each user utterance; true while
/// the user is talking.
fn trackTalker(talker: *ui_core.Talker) bool {
    if (talker.feed(mic.level())) {
        if (xvf.readBeamLed()) |idx| talker.lockBeam(idx, DIR_OFFSET);
    }
    return talker.talking;
}

/// ACTIVE: agent listening. The whole ring is green so it reads from across
/// the room; a bright flash marks the moment it starts listening, and a
/// brighter beam points at you while you talk.
fn renderListening(age: u32, talker: *ui_core.Talker) void {
    const user_talking = trackTalker(talker);
    if (age < FLASH_FRAMES) {
        xvf.setLeds(.{ui_core.listeningFlashColor(age)} ** 12);
    } else if (user_talking) {
        ringOn(LISTEN, talker.last_led, BEAM, HALO);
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
    const r = ui_core.triangleWave(age, 16, SPEAK_MIN, SPEAK_MAX);
    xvf.setLeds(.{rgb(@intCast(r), 0, @intCast(@min(255, r * 8 / 5)))} ** 12);
}

/// ENDED: red ring held briefly, then faded to off — "hung up".
fn renderEnded(age: u32) void {
    xvf.setLeds(.{ui_core.endedColor(age)} ** 12);
}

/// USB: amber DoA beam — the PC has the mic.
fn renderUsb(talker: *ui_core.Talker) void {
    if (trackTalker(talker)) {
        ring(talker.last_led, USB_BEAM, USB_HALO);
    } else {
        ring(talker.last_led, USB_HELD, USB_HELD);
    }
}

fn uiTask(_: ?*anyopaque) callconv(.c) void {
    var talker = ui_core.Talker{};
    var ring_state = ui_core.RingState{};
    var frame: u32 = 0;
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

        const step = ring_state.step(frame, state_mailbox.poll());
        if (step.changed) {
            log.info("ring: {s} -> {s}", .{ @tagName(step.from), @tagName(step.state) });
        }
        if (muted) {
            xvf.setLeds(.{OFF} ** 12);
            talker.reset();
        } else switch (step.state) {
            .idle => {
                renderIdle(frame);
                talker.reset();
            },
            .waking => {
                renderWaking(frame);
                talker.reset();
            },
            .thinking => {
                renderThinking(frame);
                talker.reset();
            },
            .speaking => {
                renderSpeaking(step.age);
                talker.reset();
            },
            .active => renderListening(step.age, &talker),
            .usb => renderUsb(&talker),
            .ended => {
                renderEnded(step.age);
                talker.reset();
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
