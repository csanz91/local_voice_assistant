//! When to retry the WiFi after a disconnection. Always retries with
//! exponential backoff up to MAX_PAUSE_MS so an outage or slow router never
//! leaves the unit offline permanently.

const std = @import("std");

pub const FIRST_PAUSE_MS: u32 = 1_000;
pub const MAX_PAUSE_MS: u32 = 180_000;

pub const State = struct {
    failures: u32 = 0,

    pub fn gotIp(self: *State) void {
        self.failures = 0;
    }

    pub fn disconnected(self: *State) u32 {
        defer self.failures +|= 1;
        return pauseAfter(self.failures);
    }
};

fn pauseAfter(failures: u32) u32 {
    const doublings = std.math.log2_int(u32, MAX_PAUSE_MS / FIRST_PAUSE_MS) + 1;
    if (failures >= doublings) return MAX_PAUSE_MS;
    return @min(MAX_PAUSE_MS, FIRST_PAUSE_MS << @intCast(failures));
}
