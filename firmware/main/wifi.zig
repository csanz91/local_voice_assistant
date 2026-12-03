const wifi_core = @import("core/wifi_core.zig");

var state = wifi_core.State{};

export fn chasqui_wifi_begin() callconv(.c) void {
    state = .{};
}

export fn chasqui_wifi_got_ip() callconv(.c) void {
    state.gotIp();
}

export fn chasqui_wifi_next_attempt_ms() callconv(.c) i32 {
    return @intCast(state.disconnected());
}
