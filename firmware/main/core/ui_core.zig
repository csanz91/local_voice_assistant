//! Pure host-tested state machine, colour math and talker hysteresis for the
//! XVF3800 LED ring (used by `../xvf_ui.zig`).

const std = @import("std");

pub const State = enum(u8) { idle, waking, active, usb, thinking, speaking, ended };

/// The XVF LED ring takes colour bytes in BGR order (calibrated on hardware:
/// byte0=blue, byte1=green, byte2=red). Author colours as rgb() and the swap
/// lives here only.
pub fn rgb(r: u8, g: u8, b: u8) [3]u8 {
    return .{ b, g, r };
}

pub const OFF = [3]u8{ 0, 0, 0 };
pub const LISTEN = rgb(0, 45, 10); // ACTIVE: whole ring green — "your turn, I'm listening"
pub const LISTEN_FLASH = rgb(30, 160, 40); // first frames of ACTIVE: "connected, go ahead"
pub const ENDED = rgb(120, 6, 0); // hang-up: red, held then faded

pub const ENDED_HOLD: u32 = 8; // ~0.65s solid
pub const ENDED_FADE: u32 = 14; // ~1.1s fade to off
pub const FLASH_FRAMES: u32 = 5; // ~0.4s ACTIVE entry flash
pub const VOICE_ON: u32 = 6000; // start-of-utterance level (hysteresis)
pub const VOICE_OFF: u32 = 3000; // end-of-utterance level

const ENDED_PENDING_BIT: u32 = 1 << 8;

/// Lock-free single-word (Xtensa 32-bit atomic) mailbox carrying the requested
/// ring state plus a latched `.ended` edge.
///
/// `teardownActiveSession()` sets `.ended` and the main loop immediately calls
/// `startWakeDetection()` -> `.idle` microseconds later, while `uiTask` polls
/// every 80 ms. Preserving `ENDED_PENDING_BIT` across `.idle` writes guarantees
/// the hang-up fade always runs, while any active transition (`.waking`, `.usb`,
/// etc.) clears it and cuts the fade short.
pub const StateMailbox = struct {
    raw: std.atomic.Value(u32) = .init(@intFromEnum(State.idle)),

    pub const Poll = struct {
        state: State,
        ended_latched: bool,
    };

    pub fn set(self: *StateMailbox, s: State) void {
        switch (s) {
            .ended => self.raw.store(@as(u32, @intFromEnum(State.ended)) | ENDED_PENDING_BIT, .release),
            .idle => {
                var cur = self.raw.load(.acquire);
                while (true) {
                    const next = (cur & ENDED_PENDING_BIT) | @as(u32, @intFromEnum(State.idle));
                    cur = self.raw.cmpxchgWeak(cur, next, .acq_rel, .acquire) orelse return;
                }
            },
            else => self.raw.store(@as(u32, @intFromEnum(s)), .release),
        }
    }

    pub fn poll(self: *StateMailbox) Poll {
        const prev = self.raw.fetchAnd(~ENDED_PENDING_BIT, .acq_rel);
        return .{
            .state = @enumFromInt(@as(u8, @truncate(prev))),
            .ended_latched = (prev & ENDED_PENDING_BIT) != 0,
        };
    }
};

pub const Step = struct {
    state: State,
    age: u32,
    changed: bool,
    from: State,
};

pub const RingState = struct {
    shown: State = .idle,
    entered: u32 = 0,

    pub fn step(self: *RingState, frame: u32, polled: StateMailbox.Poll) Step {
        var state = polled.state;
        const restart_ended = polled.ended_latched and (state == .idle or state == .ended);
        if (restart_ended) {
            state = .ended;
        } else if (state == .idle and self.shown == .ended and frame -% self.entered < ENDED_HOLD + ENDED_FADE) {
            // IDLE is re-armed right after the teardown: let the hang-up fade
            // finish first. Anything else (a new wake, USB) cuts it short.
            state = .ended;
        }

        const prev = self.shown;
        if (state != self.shown or restart_ended) {
            // Listening right after the agent spoke is a turn change, not a
            // new session: skip the entry flash there.
            const turn = state == .active and (self.shown == .speaking or self.shown == .thinking);
            self.shown = state;
            self.entered = if (turn) frame -% FLASH_FRAMES else frame;
        }
        return .{
            .state = state,
            .age = frame -% self.entered,
            .changed = state != prev,
            .from = prev,
        };
    }
};

/// Integer triangle wave `lo..hi..lo` over `period` ticks (no float — Xtensa
/// runtime lacks the 128-bit division std.math float formatting pulls in).
pub fn triangleWave(t: u32, period: u32, lo: u32, hi: u32) u32 {
    const half = period / 2;
    const p = t % period;
    const tri = if (p < half) p else period - p; // 0..half..0
    return lo + tri * (hi - lo) / half;
}

/// Scale every channel by num/den (integer only).
pub fn scale(col: [3]u8, num: u32, den: u32) [3]u8 {
    return .{
        @intCast(@as(u32, col[0]) * num / den),
        @intCast(@as(u32, col[1]) * num / den),
        @intCast(@as(u32, col[2]) * num / den),
    };
}

/// Linearly interpolate `from` -> `to` over `total` steps (`step_idx` in 0..total).
pub fn lerpColor(from: [3]u8, to: [3]u8, step_idx: u32, total: u32) [3]u8 {
    const rem = total - step_idx;
    return .{
        @intCast((@as(u32, from[0]) * rem + @as(u32, to[0]) * step_idx) / total),
        @intCast((@as(u32, from[1]) * rem + @as(u32, to[1]) * step_idx) / total),
        @intCast((@as(u32, from[2]) * rem + @as(u32, to[2]) * step_idx) / total),
    };
}

/// Listening entry flash colour: smoothly interpolates `LISTEN_FLASH` down to
/// `LISTEN` across `0..FLASH_FRAMES - 1`, never dipping below `LISTEN`.
pub fn listeningFlashColor(age: u32) [3]u8 {
    if (age >= FLASH_FRAMES) return LISTEN;
    return lerpColor(LISTEN_FLASH, LISTEN, age, FLASH_FRAMES);
}

/// Hang-up ring colour: held at full `ENDED` for `ENDED_HOLD` frames, then
/// strictly fades over `ENDED_FADE` frames (`ENDED_FADE/(ENDED_FADE+1)` down to
/// `1/(ENDED_FADE+1)`) before landing on `OFF`.
pub fn endedColor(age: u32) [3]u8 {
    if (age < ENDED_HOLD) return ENDED;
    if (age < ENDED_HOLD + ENDED_FADE) {
        return scale(ENDED, ENDED_HOLD + ENDED_FADE - age, ENDED_FADE + 1);
    }
    return OFF;
}

/// Tracks whether the user is currently talking (mic level hysteresis) and the
/// locked DoA LED index for the duration of the utterance.
pub const Talker = struct {
    last_led: u8 = 0,
    talking: bool = false,

    pub fn reset(self: *Talker) void {
        self.talking = false;
    }

    /// Feeds one mic level sample. Returns true on the rising edge (utterance
    /// start) so the caller can lock the DoA beam LED once.
    pub fn feed(self: *Talker, lvl: u32) bool {
        if (!self.talking and lvl > VOICE_ON) {
            self.talking = true;
            return true;
        }
        if (self.talking and lvl < VOICE_OFF) {
            self.talking = false;
        }
        return false;
    }

    pub fn lockBeam(self: *Talker, beam_led: u8, dir_offset: u8) void {
        self.last_led = (beam_led + dir_offset) % 12;
    }
};
