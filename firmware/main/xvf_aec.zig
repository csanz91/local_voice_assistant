//! AEC reference-chain diagnostics over the XVF3800 control interface.
//!
//! The XVF's AEC needs the far-end reference (what the speaker plays) on its
//! I2S input to have anything to cancel. Before tuning delays or gains, these
//! reads answer the prior question: is the reference arriving, and has the AEC
//! ever converged against it?
//!
//! Command IDs extracted from the official command map (libcommand_map.dylib,
//! reSpeaker_XVF3800_USB_4MIC_ARRAY host_control) — resid/cmd/type verified
//! against the XVF3800 User Guide appendix:
//!
//!   AEC servicer (resid 33): AECPATHCHANGE=0, AECCONVERGED=3, FAR_EXTGAIN=5,
//!     RT60=9, NUM_FARENDS=72
//!   Audio manager (resid 35): MIC_GAIN=0, REF_GAIN=1, I2S_INACTIVE=24,
//!     SYS_DELAY=26
//!
//! Wire protocol (same as xvf_dfu): write [resid, cmd|0x80, n+1], read n+1
//! bytes where byte 0 is a status code (0 = OK) and the rest is the payload,
//! little-endian.

const std = @import("std");
const core = @import("core/aec_core.zig");
const dfu = @import("xvf_dfu.zig");
const c = @import("csdk.zig");
const cfg = @import("config.zig");

const log = std.log.scoped(.xvf_aec);

const READ_BIT: u8 = 0x80;
const RESID_AEC: u8 = 33;
const RESID_AUDIO_MGR: u8 = 35;

const AEC_AECPATHCHANGE: u8 = 0;
const AEC_AECSILENCELEVEL: u8 = 2; // 2×f32 (set,cur): power threshold for the adaptive filter; high ⇒ AEC treats far-end as silence
const AEC_AECCONVERGED: u8 = 3;
const AEC_FAR_EXTGAIN: u8 = 5;
const AEC_RT60: u8 = 9;
const SHF_BYPASS: u8 = 70;
const AEC_NUM_FARENDS: u8 = 72;
const AEC_CURRENT_IDLE_TIME: u8 = 77; // CPU-profiling idle counter (10ns ticks), NOT far-end activity
const AEC_SPENERGY_VALUES: u8 = 80;
// Fixed (non-adaptive) beams: with these ON the beamformer stops tracking, so
// the mic→echo path is stationary — the test for the "jittering filter" cause.
const AEC_FIXEDBEAMSONOFF: u8 = 37;
const AEC_FIXEDBEAMSAZIMUTH: u8 = 81;
const AEC_FIXEDBEAMSELEVATION: u8 = 82;

const MGR_MIC_GAIN: u8 = 0;
const MGR_REF_GAIN: u8 = 1;
const MGR_I2S_INPUT_PACKED: u8 = 10;
const MGR_SELECTED_CHANNELS: u8 = 12;
const MGR_OP_ALL: u8 = 23;
const MGR_I2S_INACTIVE: u8 = 24;
const MGR_FAR_END_DSP_ENABLE: u8 = 25;
const MGR_SYS_DELAY: u8 = 26;
const MGR_I2S_DAC_DSP_ENABLE: u8 = 27;

const STATUS_RETRY: u8 = 0x40; // servicer busy fetching from the DSP — re-issue

fn readBytes(resid: u8, cmd: u8, comptime n: usize) ?[n]u8 {
    const req = [_]u8{ resid, cmd | READ_BIT, n + 1 };
    var resp: [n + 1]u8 = undefined;
    var attempt: u32 = 0;
    while (attempt < 30) : (attempt += 1) {
        if (!dfu.ctrlTransfer(&req, &resp)) return null;
        if (resp[0] == 0) return resp[1 .. n + 1].*;
        if (resp[0] != STATUS_RETRY) break;
        c.vTaskDelay(5);
    }
    log.warn("cmd {d}/{d} status={d}", .{ resid, cmd, resp[0] });
    return null;
}

fn readI32(resid: u8, cmd: u8) ?i32 {
    const b = readBytes(resid, cmd, 4) orelse return null;
    return core.readI32LE(&b);
}

fn readF32(resid: u8, cmd: u8) ?f32 {
    const b = readBytes(resid, cmd, 4) orelse return null;
    return core.readF32LE(&b);
}

fn readU8(resid: u8, cmd: u8) ?u8 {
    const b = readBytes(resid, cmd, 1) orelse return null;
    return b[0];
}

fn writeI32(resid: u8, cmd: u8, v: i32) bool {
    const req = core.makeI32Write(resid, cmd, v);
    return dfu.ctrlWriteOnly(&req);
}

fn writeF32Pair(resid: u8, cmd: u8, a: f32, b: f32) bool {
    const req = core.makeF32PairWrite(resid, cmd, a, b);
    return dfu.ctrlWriteOnly(&req);
}

fn floatsClose(actual: f32, expected: f32, eps: f32) bool {
    return core.floatsClose(actual, expected, eps);
}

const F32Pair = core.F32Pair;

fn readF32Pair(resid: u8, cmd: u8) ?F32Pair {
    const b = readBytes(resid, cmd, 8) orelse return null;
    return core.readF32PairLE(&b);
}

fn writeF32PairVerified(resid: u8, cmd: u8, a: f32, b: f32, comptime name: []const u8) bool {
    if (!writeF32Pair(resid, cmd, a, b)) {
        log.err(name ++ " write failed", .{});
        return false;
    }
    const rb = readF32Pair(resid, cmd) orelse {
        log.err(name ++ " readback failed", .{});
        return false;
    };
    const eps: f32 = 0.01; // radians (~0.6°) — float round-trip tolerance
    if (!floatsClose(rb.first, a, eps) or !floatsClose(rb.second, b, eps)) {
        log.err(name ++ " readback mismatch", .{});
        return false;
    }
    return true;
}

/// Float → milli-units integer for logging. MUST be overflow-safe: these
/// floats come from I2C reads, and one garbage/huge value fed to a bare
/// @intFromFloat panicked and REBOOTED the device mid-session (confirmed by
/// backtrace). NaN → -2, out-of-range clamps.
fn scaled(v: ?f32, mul: f32) i32 {
    return core.scaled(v, mul);
}

fn milli(v: ?f32) i32 {
    return core.milli(v);
}

/// Write a float command and confirm it took by reading it back. An ACKed
/// write that didn't take leaves the AEC misconfigured in a way no later
/// symptom points back here.
fn writeF32Verified(resid: u8, cmd: u8, v: f32, comptime name: []const u8) bool {
    const b: [4]u8 = @bitCast(v);
    const req = [_]u8{ resid, cmd, 4, b[0], b[1], b[2], b[3] };
    if (!dfu.ctrlWriteOnly(&req)) {
        log.err(name ++ " write failed", .{});
        return false;
    }
    const rb = readF32(resid, cmd) orelse {
        log.err(name ++ " readback failed", .{});
        return false;
    };
    if (!floatsClose(rb, v, 0.01)) {
        log.err(name ++ " readback {d}m != {d}m", .{ milli(rb), milli(v) });
        return false;
    }
    return true;
}

fn writeU8Verified(resid: u8, cmd: u8, v: u8, comptime name: []const u8) bool {
    const req = [_]u8{ resid, cmd, 1, v };
    if (!dfu.ctrlWriteOnly(&req)) {
        log.err(name ++ " write failed", .{});
        return false;
    }
    const rb = readU8(resid, cmd) orelse {
        log.err(name ++ " readback failed", .{});
        return false;
    };
    if (rb != v) {
        log.err(name ++ " readback {d} != {d}", .{ rb, v });
        return false;
    }
    return true;
}

fn writeI32Verified(resid: u8, cmd: u8, v: i32, comptime name: []const u8) bool {
    if (!writeI32(resid, cmd, v)) {
        log.err(name ++ " write failed", .{});
        return false;
    }
    const rb = readI32(resid, cmd) orelse {
        log.err(name ++ " readback failed", .{});
        return false;
    };
    if (rb != v) {
        log.err(name ++ " readback {d} != {d}", .{ rb, v });
        return false;
    }
    return true;
}

/// Fix the factory AEC configuration to meet the XMOS convergence preconditions.
///
/// Two factory gains violate the tuning guide simultaneously, and their fix was
/// never tested together:
///   - REF_GAIN=8.0 (default 1.5): ×8 at full-scale playback digitally clips the
///     AEC's internal reference → the linear filter can't correlate → no converge.
///   - MIC_GAIN=90 (default 10): the mic must sit ≥6 dB BELOW the reference or the
///     filter coefficients exceed 0 dB and destabilise. 90 puts it far above.
/// REF_GAIN=1.0 + MIC_GAIN=10 satisfies both. NOTE: mic_gain 90→10 drops the
/// captured ASR level 9× — xvf_pcm SHIFT must be re-tuned for production.
///
/// FAR_EXTGAIN is dB = external gain past the reference tap; our tap is after the
/// ESP sw-vol and the AIC3104 is 0 dB → 0.0 (factory) is correct. The 1.0 we
/// shipped earlier was a placebo from the FAR_EXTGAIN misdiagnosis.
pub fn applyConfig() bool {
    if (!writeF32Verified(RESID_AUDIO_MGR, MGR_REF_GAIN, 1.0, "REF_GAIN")) return false;
    if (!writeF32Verified(RESID_AEC, AEC_FAR_EXTGAIN, 0.0, "FAR_EXTGAIN")) return false;
    // MIC_GAIN restored to factory 90 EXPLICITLY: the XVF keeps its config across
    // esp_restart, so the diagnostic mic_gain=10 would linger and starve the ASR
    // level. 90 is the level xvf_pcm SHIFT is tuned for. mic_gain=10 was tested
    // for AEC convergence and did NOT help — ASR level wins.
    if (!writeF32Verified(RESID_AUDIO_MGR, MGR_MIC_GAIN, 90.0, "MIC_GAIN")) return false;

    // Far-end DSP path. With this off the far-end activity detector reads no
    // energy (spenergy stays 0) and the AEC never adapts — converged=0 and the
    // loudspeaker couples straight into the mic. It was 1 during every successful
    // convergence run, but only as a leftover manual write: the XVF reverts to its
    // build default (0) on POWER-CYCLE (not esp_restart), so unplugging the unit
    // silently killed the AEC. Pin it here, fail closed like the beam writes.
    if (!writeU8Verified(RESID_AUDIO_MGR, MGR_FAR_END_DSP_ENABLE, 1, "FAR_END_DSP_ENABLE")) return false;

    // Fixed beam. The adaptive beamformer continuously changes the mic→echo path,
    // which prevents the AEC from ever locking a stable echo model (confirmed on
    // hardware: adaptive → never converges; fixed → converges in ~1s, filter peak
    // ~0.025 at a stable tap). Freezing it is the prerequisite for full-duplex, so
    // these writes MUST fail closed: if the beam is not actually fixed the AEC
    // won't converge, and a caller that trusts our `true` would open the mic on an
    // uncancelled echo. Always written explicitly (the XVF persists config across
    // esp_restart) so a unit that once had it on reverts cleanly when off.
    if (cfg.fixed_beam) {
        const az = cfg.fixed_beam_azimuth_deg * std.math.pi / 180.0;
        if (!writeF32PairVerified(RESID_AEC, AEC_FIXEDBEAMSAZIMUTH, az, az, "FIXEDBEAMSAZIMUTH")) return false;
        if (!writeF32PairVerified(RESID_AEC, AEC_FIXEDBEAMSELEVATION, 0.0, 0.0, "FIXEDBEAMSELEVATION")) return false;
    }
    if (!writeI32Verified(RESID_AEC, AEC_FIXEDBEAMSONOFF, if (cfg.fixed_beam) 1 else 0, "FIXEDBEAMSONOFF")) return false;

    // Cap the comms-channel AGC. Factory max gain is 32x, and after a silent
    // room the AGC sits near the top: the FIRST words after the wake word
    // arrive amplified and clip, then the AGC backs off (attack ~0.9s) and the
    // rest of the conversation is clean. Measured on a real session: the
    // pre-roll (the only recording that captures that onset) came out 8.6 dB
    // hotter than the live audio and carried 93% of the clipped samples, while
    // the LiveKit track — which starts after the hand-off — was clean.
    // 8x keeps ~18 dB of distance normalisation for far-field talkers.
    // Tuning knob: if the onset still clips, drop it further before touching
    // xvf_pcm's SHIFT (which would cost level across the whole conversation).
    // Not fail-closed on purpose: this is comfort tuning, not an AEC
    // precondition, so a failed write must not disable full-duplex.
    if (!writeF32Verified(RESID_PP, PP_AGCMAXGAIN, 8.0, "AGC_MAXGAIN")) {
        log.warn("AGC max gain not applied — onset may clip", .{});
    }

    // AGC reaction time, factory 0.9s. That is slower than the wake word
    // itself (~0.5s), so the FIRST utterance after silence still overshoots
    // even with the gain capped: measured 0 clipped samples across a 34s
    // conversation but ~300 inside the wake word burst. 0.25s bites within
    // that burst. Do not go much lower: a fast-moving AGC pumps between
    // syllables AND keeps changing the mic→echo transfer function, which is
    // exactly what the fixed beam exists to avoid (AEC convergence).
    if (!writeF32Verified(RESID_PP, PP_AGCTIME, 0.25, "AGC_TIME")) {
        log.warn("AGC time not applied — onset may clip", .{});
    }

    log.info("AEC config applied & verified: ref_gain=1.0 far_extgain=0.0 mic_gain=90.0 far_end_dsp=1 fixed_beam={}", .{cfg.fixed_beam});
    return true;
}

// NOTE (2026-07-03): the first self-test's "routing problem" was WRONG — primary
// XMOS docs (multi-agent research) show AEC_CURRENT_IDLE_TIME is a CPU-profiling
// counter (10ns ticks), not far-end activity, so "never resets" meant nothing;
// and the far_end_w_gain mux the probe read IS the AEC's input, so the reference
// does reach it. inthost is an INT build (far-end by I2S slot 0, native, no
// source selector). Real cause = operating conditions: the untested gain combo
// above + probe excitation — a pure 1 kHz tone at 0.85 FS is single-band + hits
// speaker THD; XMOS converges on WHITE NOISE at moderate level (probe below).

/// One-shot configuration snapshot. Call at boot after the XVF is confirmed.
pub fn logConfig() void {
    const farends = readI32(RESID_AEC, AEC_NUM_FARENDS) orelse -1;
    const sys_delay = readI32(RESID_AUDIO_MGR, MGR_SYS_DELAY) orelse -999;
    const i2s_inactive = readU8(RESID_AUDIO_MGR, MGR_I2S_INACTIVE) orelse 255;
    const ref_gain = readF32(RESID_AUDIO_MGR, MGR_REF_GAIN);
    const mic_gain = readF32(RESID_AUDIO_MGR, MGR_MIC_GAIN);
    const far_extgain = readF32(RESID_AEC, AEC_FAR_EXTGAIN);
    log.info("config: farends={d} sys_delay={d} i2s_inactive={d} ref_gain={d}m mic_gain={d}m far_extgain={d}m", .{
        farends, sys_delay, i2s_inactive, milli(ref_gain), milli(mic_gain), milli(far_extgain),
    });

    const input_packed = readU8(RESID_AUDIO_MGR, MGR_I2S_INPUT_PACKED) orelse 255;
    if (readBytes(RESID_AUDIO_MGR, MGR_OP_ALL, 12)) |op| {
        log.info("routing: input_packed={d} op_all={d} {d} {d} {d} {d} {d} {d} {d} {d} {d} {d} {d}", .{
            input_packed, op[0], op[1], op[2], op[3], op[4], op[5], op[6], op[7], op[8], op[9], op[10], op[11],
        });
    } else {
        log.info("routing: input_packed={d} op_all=<read failed>", .{input_packed});
    }

    // Kill switches that would leave the AEC inert even with signal present.
    const bypass = readU8(RESID_AEC, SHF_BYPASS) orelse 255;
    const far_dsp = readU8(RESID_AUDIO_MGR, MGR_FAR_END_DSP_ENABLE) orelse 255;
    const dac_dsp = readU8(RESID_AUDIO_MGR, MGR_I2S_DAC_DSP_ENABLE) orelse 255;
    const sel = readBytes(RESID_AUDIO_MGR, MGR_SELECTED_CHANNELS, 2) orelse [2]u8{ 255, 255 };
    log.info("switches: shf_bypass={d} far_end_dsp_enable={d} i2s_dac_dsp_enable={d} selected_channels={d},{d}", .{
        bypass, far_dsp, dac_dsp, sel[0], sel[1],
    });

    // Adaptive-filter silence threshold (33/2, set+cur floats). Default ~1e-9;
    // scaled ×1e9 so a high value (ReSpeaker raising it = AEC treats far-end as
    // silence, never adapting) is visible where milli-units would read 0.
    if (readBytes(RESID_AEC, AEC_AECSILENCELEVEL, 8)) |b| {
        const set: f32 = @bitCast(std.mem.readInt(u32, b[0..4], .little));
        const cur: f32 = @bitCast(std.mem.readInt(u32, b[4..8], .little));
        log.info("aec detector: silence_level_set={d}n silence_level_cur={d}n (×1e9)", .{ scaled(set, 1e9), scaled(cur, 1e9) });
    }

    logPpConfig();
}

// ── Post-processor (comms channel) inventory ─────────────────────────────────
// The PP is the DSP we currently bypass by tapping the raw ASR beam: residual
// echo suppression (linear tail + NON-LINEAR — the full-duplex-with-tracking
// candidate), AGC (distance normalization), NS, limiter. Dumped read-only at
// boot so we know what THIS build ships (Seeed changed defaults before:
// REF_GAIN=8.0) before we start exploiting it.
const RESID_PP: u8 = 17;
const PP_AGCONOFF: u8 = 10;
const PP_AGCMAXGAIN: u8 = 11;
const PP_AGCDESIREDLEVEL: u8 = 12;
const PP_AGCGAIN: u8 = 13;
const PP_AGCTIME: u8 = 14;
const PP_LIMITONOFF: u8 = 19;
const PP_LIMITPLIMIT: u8 = 20;
const PP_MIN_NS: u8 = 21;
const PP_MIN_NN: u8 = 22;
const PP_ECHOONOFF: u8 = 23;
const PP_GAMMA_E: u8 = 24;
const PP_GAMMA_ETAIL: u8 = 25;
const PP_GAMMA_ENL: u8 = 26;
const PP_NLATTENONOFF: u8 = 27;
const PP_NLAEC_MODE: u8 = 28;
const PP_FMIN_SPEINDEX: u8 = 30;
const PP_DTSENSITIVE: u8 = 31;
const PP_ATTNS_MODE: u8 = 32;
const PP_ATTNS_NOMINAL: u8 = 33;
const PP_ATTNS_SLOPE: u8 = 34;

fn logPpConfig() void {
    log.info("pp echo: echoonoff={d} gamma_e={d}m gamma_etail={d}m gamma_enl={d}m nlatten={d} nlaec_mode={d} dtsensitive={d}", .{
        readI32(RESID_PP, PP_ECHOONOFF) orelse -1,
        milli(readF32(RESID_PP, PP_GAMMA_E)),
        milli(readF32(RESID_PP, PP_GAMMA_ETAIL)),
        milli(readF32(RESID_PP, PP_GAMMA_ENL)),
        readI32(RESID_PP, PP_NLATTENONOFF) orelse -1,
        readI32(RESID_PP, PP_NLAEC_MODE) orelse -1,
        readI32(RESID_PP, PP_DTSENSITIVE) orelse -1,
    });
    log.info("pp agc: on={d} maxgain={d}m desired={d}m gain={d}m time={d}m limiter={d} plimit={d}m", .{
        readI32(RESID_PP, PP_AGCONOFF) orelse -1,
        milli(readF32(RESID_PP, PP_AGCMAXGAIN)),
        milli(readF32(RESID_PP, PP_AGCDESIREDLEVEL)),
        milli(readF32(RESID_PP, PP_AGCGAIN)),
        milli(readF32(RESID_PP, PP_AGCTIME)),
        readI32(RESID_PP, PP_LIMITONOFF) orelse -1,
        milli(readF32(RESID_PP, PP_LIMITPLIMIT)),
    });
    log.info("pp ns: min_ns={d}m min_nn={d}m attns_mode={d} attns_nominal={d}m attns_slope={d}m fmin_speindex={d}m", .{
        milli(readF32(RESID_PP, PP_MIN_NS)),
        milli(readF32(RESID_PP, PP_MIN_NN)),
        readI32(RESID_PP, PP_ATTNS_MODE) orelse -1,
        milli(readF32(RESID_PP, PP_ATTNS_NOMINAL)),
        milli(readF32(RESID_PP, PP_ATTNS_SLOPE)),
        milli(readF32(RESID_PP, PP_FMIN_SPEINDEX)),
    });
}

/// AEC runtime state. Call during/after speaker playback: if the reference
/// chain works, `converged` flips to 1 (and latches, per XMOS: never reset once
/// set) once the AEC has seen far-end audio. rt60 is the room reverb estimate
/// in ms. The config reads (far_extgain, ref_gain, i2s_inactive) are cheap and
/// caught in every sample so a mid-session revert or a clipping ref_gain shows
/// up in the logs.
pub fn logState() void {
    const converged = readI32(RESID_AEC, AEC_AECCONVERGED) orelse -1;
    const path_change = readI32(RESID_AEC, AEC_AECPATHCHANGE) orelse -1;
    const rt60 = readF32(RESID_AEC, AEC_RT60);
    const idle = readI32(RESID_AEC, AEC_CURRENT_IDLE_TIME) orelse -1;
    const far_extgain = readF32(RESID_AEC, AEC_FAR_EXTGAIN);
    const ref_gain = readF32(RESID_AUDIO_MGR, MGR_REF_GAIN);
    const i2s_inactive = readU8(RESID_AUDIO_MGR, MGR_I2S_INACTIVE) orelse 255;
    // Speech energy per beam: non-zero when the mics are alive at the AEC input.
    var sp = [4]i32{ -1, -1, -1, -1 };
    if (readBytes(RESID_AEC, AEC_SPENERGY_VALUES, 16)) |b| {
        for (0..4) |i| {
            const f: f32 = @bitCast(std.mem.readInt(u32, b[i * 4 ..][0..4], .little));
            sp[i] = milli(f); // overflow-safe — this exact line rebooted the device
        }
    }
    log.info("state: converged={d} path_change={d} rt60={d}ms idle={d} far_extgain={d}m ref_gain={d}m i2s_inactive={d} spenergy={d} {d} {d} {d}", .{
        converged, path_change, milli(rt60), idle, milli(far_extgain), milli(ref_gain), i2s_inactive, sp[0], sp[1], sp[2], sp[3],
    });
}
