//! Pure session-lifecycle reducer: the choreography of an active session as a
//! replayable state machine.
//!
//! Every field bug so far (premature close under AEC silence, the tick-0 close
//! race, the stale half-duplex gate) was a SEQUENCE bug — the arithmetic lived
//! in session_core.zig and was tested, but the wiring of observations into
//! decisions lived in app.zig's poll loop and was not. This module owns that
//! wiring: app.zig feeds it events (discrete ones from the LiveKit callbacks
//! via a FreeRTOS queue, plus a 10ms tick carrying the sampled levels) and
//! executes the returned actions against the C SDK. No I/O here, so a field
//! incident's event sequence pastes straight into core_test.zig.
//!
//! Native pre-roll is a single handoff after both microphone SID and the
//! authenticated agent's roomio_audio publication. Later wakes use live input.

const session_core = @import("session_core.zig");

/// Smoothed mic peak at/above this counts as the user speaking.
pub const VOICE_LEVEL: u32 = 3000;
/// Runtime value (config.zig::load overrides it from NVS); VOICE_LEVEL is the default.
pub var voice_level: u32 = VOICE_LEVEL;
/// Render peak (>>8) over the auto_clear zero floor = agent speaking.
pub const AGENT_AUDIO_LEVEL: u32 = 1000;
pub const AEC_LOG_PERIOD_TICKS: u32 = 500;
pub const AEC_LOG_OFFSET_TICKS: u32 = 250;

/// livekit_room_get_state classified by the shell each tick. The connection is
/// still POLLED (not event-driven): the vendored SDK's on_state_changed has
/// missed transitions before (#186 family), the poll is the source of truth.
pub const Connection = enum { connecting, connected, ended };

/// Standard lk.agent.state classified from the pinned participant attributes.
pub const AgentState = enum { speaking, quiet, thinking, interrupted, close };

/// wake_stop: the user said the wake word during the call — hang up.
pub const CloseReason = enum { disconnected, agent_close, silence, max_duration, wake_stop };

/// Observations the shell samples at each 10ms tick. These stay polled rather
/// than event-driven on purpose: mic level and render peak are produced on hot
/// audio paths (atomics with fetchMax, sampled here), and the barge flag is a
/// once-per-tick swap.
pub const Tick = struct {
    connection: Connection,
    mic_level: u32 = 0,
    render_peak: u32 = 0,
    barge_request: bool = false,
};

pub const WakeOutcome = enum { accepted, policy, failed };

pub const Event = union(enum) {
    tick: Tick,
    local_wake,
    wake_result: struct { sequence: u32, outcome: WakeOutcome },
    agent_state: AgentState,
    /// Pinned agent published the standard roomio_audio output track.
    agent_active: bool,
    mic_published: bool,
    /// Result of the only native pre-roll send for this local microphone SID.
    preroll_sent: bool,
};

pub const AecLog = struct {
    echo_window: u32,
    render_peak_window: u32,
    keepalive: bool,
};

/// What the shell must do after a step. Field order is not execution order —
/// the shell applies gate/flush first (latency-sensitive), then the rest.
pub const Actions = struct {
    /// First CONNECTED tick: xvf_ui.setState(.active).
    ui_active: bool = false,
    ui_state: ?AgentState = null,
    /// Connected + roomio publication + local mic SID: stop wake capture,
    /// send native pre-roll, start the live microphone, report the result.
    handoff: bool = false,
    /// Version-2 wake control (interrupt the agent, keep the call). Nothing sets
    /// it now: an in-call wake word ends the call instead (wake_stop).
    publish_barge: bool = false,
    /// mic_src.setAgentSpeaking — the half-duplex gate.
    mic_gate: ?bool = null,
    /// Agent aborted mid-speech: dump the queued reply (av_render_flush).
    flush_render: bool = false,
    /// Periodic AEC/echo diagnostics window.
    log_aec: ?AecLog = null,
};

pub const Preroll = enum {
    /// Not attempted yet, or already delivered — nothing pending either way.
    idle,
    /// The single native stream attempt failed; continue on normal mic input.
    given_up,
};

pub const Phase = union(enum) {
    /// Room created, waiting for the first CONNECTED tick.
    connecting,
    /// CONNECTED; waiting for the agent participant before the mic handoff.
    waiting_agent,
    /// Mic handed off; the conversation is running.
    live,
    /// Terminal. The shell tears the session down; further events are ignored.
    done: CloseReason,
};

pub const State = struct {
    phase: Phase = .connecting,
    timing: session_core.Timing = .{},
    agent_ready: bool = false,
    mic_published: bool = false,
    agent_speaking: bool = false,
    observed_agent_state: bool = false,
    preroll: Preroll = .idle,
    // Diagnostics accumulated between AEC log windows.
    render_peak_window: u32 = 0,
    echo_window: u32 = 0,
    last_level: u32 = 0,

    pub fn step(self: *State, event: Event) Actions {
        if (self.phase == .done) return .{};
        switch (event) {
            .wake_result => return .{},
            .tick => |t| return self.stepTick(t),
            .local_wake => return self.stopByWake(),
            .agent_state => |s| return self.stepAgentState(s),
            .agent_active => |active| {
                self.agent_ready = active;
                return .{};
            },
            .mic_published => |ready| {
                self.mic_published = ready;
                return .{};
            },
            .preroll_sent => |ok| {
                self.notePrerollResult(ok);
                return .{};
            },
        }
    }

    fn stepAgentState(self: *State, s: AgentState) Actions {
        switch (s) {
            .speaking, .quiet, .thinking => {
                self.observed_agent_state = true;
                self.agent_speaking = (s == .speaking);
                return .{ .mic_gate = self.agent_speaking, .ui_state = s };
            },
            .interrupted => {
                // Not user activity: the silence timer keeps running from the
                // agent's last audible tick, exactly like the old callback.
                self.agent_speaking = false;
                return .{ .mic_gate = false, .flush_render = true };
            },
            .close => {
                // Server-side endpointing. The disconnect must stay
                // device-initiated — a server-side room delete can leave this
                // client stuck CONNECTED forever (#186 family).
                self.phase = .{ .done = .agent_close };
                return .{};
            },
        }
    }

    fn stepTick(self: *State, t: Tick) Actions {
        var out = Actions{};

        // Observation order is load-bearing (ported 1:1): the render-peak
        // keepalive reads last_level for the echo window, so mic level goes
        // first; the data-channel keepalive marks activity while the agent
        // holds the speaking state.
        self.last_level = t.mic_level;
        if (t.mic_level >= voice_level) self.timing.markVoiceActivity();
        if (self.agent_speaking) self.timing.markVoiceActivity();
        self.render_peak_window = @max(self.render_peak_window, t.render_peak);
        if (t.render_peak >= AGENT_AUDIO_LEVEL) self.timing.noteAgentAudio();
        if (self.timing.agentAudioActive()) {
            self.timing.markVoiceActivity();
            self.echo_window = @max(self.echo_window, self.last_level);
        }

        // Same outcome as the local_wake event; returns before any other
        // phase or close decision can overwrite wake_stop.
        if (t.barge_request) return self.stopByWake();

        if (self.timing.tick % AEC_LOG_PERIOD_TICKS == AEC_LOG_OFFSET_TICKS) {
            out.log_aec = .{
                .echo_window = self.echo_window,
                .render_peak_window = self.render_peak_window,
                .keepalive = self.timing.agentAudioActive(),
            };
            self.render_peak_window = 0;
            self.echo_window = 0;
        }

        // Phase transitions gate on THIS tick's connection snapshot, so a
        // handoff can never fire against a connection that already dropped.
        if (self.phase == .connecting and t.connection == .connected) {
            self.phase = .waiting_agent;
            out.ui_active = !self.observed_agent_state;
        }
        if (self.phase == .waiting_agent and t.connection == .connected and self.agent_ready and self.mic_published) {
            self.phase = .live;
            out.handoff = true;
        }

        // Close decisions, in the original priority order. Timing.tick is only
        // advanced on ticks that DON'T close, so the shell's close logs read
        // the same tick the decision was made on.
        if (t.connection == .ended) {
            self.phase = .{ .done = .disconnected };
        } else if (self.timing.silenceExpired()) {
            self.phase = .{ .done = .silence };
        } else if (self.timing.maxDurationReached()) {
            self.phase = .{ .done = .max_duration };
        } else {
            self.timing.tick += 1;
        }
        return out;
    }

    /// The wake word during a call ends it. The shell has already closed the
    /// receive gate; flush the queued reply so the speaker stops now, not after
    /// the graceful close. The teardown that follows stops the mic.
    fn stopByWake(self: *State) Actions {
        self.agent_speaking = false;
        self.phase = .{ .done = .wake_stop };
        return .{ .flush_render = true };
    }

    fn notePrerollResult(self: *State, ok: bool) void {
        if (ok) {
            self.preroll = .idle;
            return;
        }
        // Native RoomIO consumes one stream per SID. A partial send must never
        // be retried as a second handoff; continue with the normal microphone.
        self.preroll = .given_up;
    }
};
