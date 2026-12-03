//! Pure helpers for the GPT-Live wake backlog (profile mode gpt_live).
//!
//! GPT-Live over WebRTC only takes input audio from the RTP track, so what the
//! user said between the wake word and session.started is replayed through
//! the normal capture source instead: mic_src serves the 16 kHz pre-roll ring
//! upsampled to 48 kHz, faster than real time (capped), until it catches up
//! with the wake task, then switches to live I2S. RTP timestamps follow the
//! frame pts (esp_peer calc_timestamp), so the server sees contiguous speech;
//! its input timeline is media time, not arrival time (probe 2026-11-27,
//! tools/protocol/probe_gpt_live_burst.py). No I/O; host-tested.

const decimator = @import("decimator.zig");

pub const RATE_IN: u32 = 16000;
pub const RATE_OUT: u32 = 48000;
pub const FACTOR: usize = RATE_OUT / RATE_IN;
pub const FRAME_US: i64 = 20_000;
/// 20 ms at 48 kHz, the capture frame the Opus sink asks for.
pub const FRAME_OUT: usize = RATE_OUT / 50;
pub const FRAME_IN: usize = FRAME_OUT / FACTOR;
/// Drain speed. The probe kept every rate up to instant, but an instant 4 s
/// burst replied 2.2 s after it ended (the server ingests at a bounded rate)
/// while 3–4x replied in ~1 s. 3x also bounds the Opus encoder load.
pub const RATE_X: i64 = 3;
/// Replay from this long before the detection instant. Detection fires after
/// the word (5-inference sliding window), so this keeps a request that starts
/// right after the wake word whole without replaying it or room noise. Tuned
/// on okay_nabu (30 ms/inference); ok_chaski infers every 20 ms and may fire
/// sooner after the word ends — check replays on device for a wake-word tail.
pub const WAKE_LEAD_MS: u32 = 200;
pub const WAKE_LEAD_SAMPLES: usize = RATE_IN * WAKE_LEAD_MS / 1000;

const TAPS = decimator.FIR_TAPS;
const PHASE_TAPS = (TAPS + FACTOR - 1) / FACTOR;

/// Per-phase gain (Q30 reciprocal of the branch sum): the three polyphase branches of the decimator's FIR do
/// not sum to exactly a third of it (10980/10894/10894), which would ripple
/// the output at 16 kHz. Normalizing each to unity keeps DC flat.
const PHASE_GAIN: [FACTOR]i64 = blk: {
    var gains: [FACTOR]i64 = undefined;
    for (0..FACTOR) |p| {
        var sum: i64 = 0;
        var tap = p;
        while (tap < TAPS) : (tap += FACTOR) sum += decimator.FIR_Q15[tap];
        gains[p] = @divTrunc((1 << 30) + @divTrunc(sum, 2), sum);
    }
    break :blk gains;
};

/// 3x polyphase interpolator with the decimator's 6.8 kHz low-pass, each phase
/// normalized to unity DC gain. Same band as the 16 kHz source; images above
/// 8 kHz are attenuated like the decimator's aliases.
pub const Upsampler = struct {
    history: [PHASE_TAPS]i32 = [_]i32{0} ** PHASE_TAPS,

    pub fn reset(self: *Upsampler) void {
        self.* = .{};
    }

    /// Writes `input.len * FACTOR` samples to `out`. Returns the output peak.
    pub fn process(self: *Upsampler, input: []const i16, out: []i16) u32 {
        var peak: u32 = 0;
        for (input, 0..) |sample, n| {
            var j: usize = PHASE_TAPS - 1;
            while (j > 0) : (j -= 1) self.history[j] = self.history[j - 1];
            self.history[0] = sample;
            inline for (0..FACTOR) |p| {
                var acc: i64 = 0;
                inline for (0..PHASE_TAPS) |k| {
                    const tap = k * FACTOR + p;
                    if (tap < TAPS) acc += @as(i64, decimator.FIR_Q15[tap]) * self.history[k];
                }
                const v = clamp16((acc * PHASE_GAIN[p]) >> 30);
                out[n * FACTOR + p] = v;
                const a: u32 = @abs(@as(i32, v));
                if (a > peak) peak = a;
            }
        }
        return peak;
    }
};

fn clamp16(v: i64) i16 {
    return @intCast(@max(-32768, @min(32767, v)));
}

/// Earliest time (µs) the `served`-th backlog frame may leave, at RATE_X.
pub fn dueUs(start_us: i64, served: u32) i64 {
    return start_us + @divTrunc(@as(i64, served) * FRAME_US, RATE_X);
}

/// Absolute ring sample the replay starts at: `lead` before the wake mark,
/// never before the ring's first sample and never more than half the ring
/// back (the writer may run a full ring past the mark).
pub fn startSample(wake_mark: u64, lead: usize, capacity: usize) u64 {
    const back = @min(@as(u64, lead), wake_mark, @as(u64, capacity / 2));
    return wake_mark - back;
}

/// Unread samples between the reader (`read_lo`, low 32 bits of its absolute
/// position) and the writer's published count. Null when the writer reset the
/// ring (mute) or lapped the reader: stop replaying, go live.
pub fn unread(published_lo: u32, read_lo: u32, capacity: usize) ?usize {
    const n: usize = published_lo -% read_lo;
    return if (n >= capacity) null else n;
}
