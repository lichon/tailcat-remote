# Tailcat

Shared Tailcat connection module for TailRemote hosts.

## Layout

```text
tailcat/
├── include/tailcat.h   # Public C++ API: config, runner, DERP proxy request/response
├── src/tailcat.cpp     # `tailcat serve` process lifecycle, key lookup, address parsing
├── src/derp_proxy.cpp  # Local DERP map rewrite + DERP request/WebSocket proxy
└── CMakeLists.txt      # Static `tailcat` library
```

The local DERP proxy tracks active tailcat tunnels and their recent traffic.
`Runner::tick()` restarts a running `tailcat serve` process when no live proxy
tunnel has been observed for 60 seconds. The Windows host calls `tick()` from
its maintenance loop. The proxied DERP map is refreshed when the configured
upstream map changes. Registering a config loader lets regeneration and
restarts pick up the latest host configuration.

The Windows host links this module and supplies the local configuration path and HTTP
fetch callback through a thin host bridge. Other hosts can reuse the same API by
providing their own platform transport implementation.
