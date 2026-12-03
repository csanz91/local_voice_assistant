//! Per-unit configuration for a Chasqui device.
//!
//! Two tiers:
//!  - The `pub var` fields below are DEFAULTS that `load()` overrides at boot from
//!    NVS (provisioned over serial by the web installer — see provisioning.c). This
//!    is what the installer's "mode" selects: full/half-duplex, fixed beam +
//!    azimuth, and the boot self-tests. Changing them is a re-provision, not a
//!    reflash.
//!  - The `pub const` fields (mic_channel) are resolved at COMPILE time — they feed
//!    comptime slot/shift selection in xvf_pcm.zig, so they still need a reflash.
//!
//! `load()` must run before any of these are read (app_main calls it right after
//! the provisioning receiver starts, before the XVF/AEC config is applied).

// NVS-backed config getters, implemented in provisioning.c. Missing keys return
// the supplied default, so an unprovisioned unit keeps the defaults below.
extern fn chasqui_cfg_get_bool(key: [*:0]const u8, def: bool) bool;
extern fn chasqui_cfg_get_i32(key: [*:0]const u8, def: i32) i32;

/// Which XVF3800 output slot the mic capture consumes.
///
/// - `.right` = raw ASR beam. Post-AEC + beamforming, but SKIPS the post-processing
///   (no noise suppression, no residual/non-linear echo suppression). Cleanest for a
///   single downstream NS pass (e.g. the agent's BVC).
/// - `.left`  = comms beam. Full post-processing: de-reverb + NS + residual-echo
///   suppression + limiter. The channel designed for full-duplex calls (the XVF
///   suppresses its own loudspeaker echo). Louder (AGC + limiter) → needs more shift.
pub const MicChannel = enum { left, right };

/// The channel this unit is installed with. COMPILE-TIME: xvf_pcm.zig derives the
/// I2S slot + gain shift from it at comptime, so changing it needs a reflash.
///
/// .left since 2026-07-08 (path B): on the self-hosted SFU there is
/// no cloud BVC, so the raw ASR beam reaches the model with NO noise suppression
/// and NO residual-echo cleanup — full-duplex feeds the agent its own voice back
/// ("se acopla") and noisy rooms degrade transcription. The comms beam provides
/// both on-chip (validated: probeDualChannel echo-rise −2 568 adaptive/unconverged
/// vs +101 655 on raw), and with BVC gone the old "double NS = tinny" concern no
/// longer applies — comms is now the single NS pass by design.
pub const mic_channel: MicChannel = .left;

/// Freeze the XVF beamformer to a fixed direction so the AEC can converge.
///
/// The adaptive beamformer tracks the talker, which continuously changes the
/// mic→echo transfer function — a non-stationary target the AEC can never lock
/// (confirmed on hardware: adaptive → AECCONVERGED stays 0 forever, filter jitters
/// at ~0.003; fixed → converges in ~1s, filter ~0.025 at a stable tap). A fixed
/// beam trades talker tracking for a working AEC, the prerequisite for dropping
/// half-duplex and running full-duplex. Full-duplex mode provisions this true;
/// half-duplex provisions it false (an adaptive beam that tracks the talker).
pub var fixed_beam: bool = true;

/// Fixed-beam azimuth in degrees. 0 = front (mic-array reference axis),
/// positive = counter-clockwise. Only used when `fixed_beam` is true.
pub var fixed_beam_azimuth_deg: f32 = 0.0;

/// Full-duplex: keep the mic live while the agent speaks instead of gating it to
/// silence (half-duplex). Only safe once the AEC actually cancels the loudspeaker
/// echo — otherwise the agent hears itself as phantom user turns. Pair with
/// `fixed_beam = true` (the AEC only converges with a fixed beam). When false,
/// the half-duplex gate + wake-word barge-in handle the echo.
pub var full_duplex: bool = true;

/// Override the defaults above with the values provisioned into NVS. Call once at
/// boot, before the config is read (XVF/AEC apply). Each missing key keeps its
/// default, so a factory/unprovisioned unit is unchanged.
pub fn load() void {
    fixed_beam = chasqui_cfg_get_bool("fixed_beam", fixed_beam);
    fixed_beam_azimuth_deg = @floatFromInt(chasqui_cfg_get_i32("beam_az", @intFromFloat(fixed_beam_azimuth_deg)));
    full_duplex = chasqui_cfg_get_bool("full_duplex", full_duplex);
    // Session timing, locally provisioned into NVS
    // (RF-40): the pure cores keep their compiled defaults as `pub const` for
    // the host tests and read these vars at runtime.
    const silence_ms = chasqui_cfg_get_i32("silence_ms", @intCast(session_core.SILENCE_TICKS * session_core.TICK_MS));
    if (silence_ms >= 5000) session_core.silence_ticks = @as(u32, @intCast(silence_ms)) / session_core.TICK_MS;
    const voice = chasqui_cfg_get_i32("voice_lvl", @intCast(session_reducer.VOICE_LEVEL));
    if (voice > 0) session_reducer.voice_level = @intCast(voice);
}

const session_core = @import("core/session_core.zig");
const session_reducer = @import("core/session_reducer.zig");
