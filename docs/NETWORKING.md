# Networking

Gamut's multiplayer runs an authoritative server. Clients predict their own character and show
everyone else interpolated from snapshots. This page covers what a session does each frame, and
the bounds a session is measured against on a real, imperfect network link. Maturity and open
gaps are in [Known limitations](KNOWN_LIMITATIONS.md#gameplay-scripting-and-ui). Scripting is in
the [script reference](SCRIPT_REFERENCE.md).

## Each frame

- The server and every client step whole 60 Hz frames (`Simulation::fixed_frames`, ADR-2613),
  whatever the display rate. An input frame is one tick on both sides, so its sequence number is
  a tick stamp.
- A client samples its input before the frame, runs the frame, and then sends the input with the
  view the frame produced (protocol 12, ADR-2614). The server applies that view instead of
  integrating the look input again. When the server holds a frame for late input, the look stays
  where the client had it.
- The server queues up to `ServerOptions::input_buffer` frames per client, so the queue absorbs
  the link's jitter. It holds the last frame when none has arrived, and merges frames beyond the
  buffer without losing presses, motion, scrolling or typing.
- Snapshots carry each entity's position and rotation as deltas against a snapshot the client
  acknowledged. They end with the client's own movement velocity for the input they acknowledge
  (protocol 13, ADR-2615).
- The client compares the server's position and velocity for an acknowledged input with its
  prediction. It blends position errors away, or snaps past `snap_distance`. A velocity error is
  applied to the character at once and to every later prediction.

## Soak bounds

`tools/net/soak.py` runs `gamut_net_soak` behind `tools/net/udp_proxy.py` (ADR-2617).
`gamut_net_soak` is a dedicated server with four clients over ENet UDP and Noise encryption, in
one process and in real time. The proxy is a separate process on real sockets. It delays, drops,
reorders and duplicates datagrams in both directions. Each client walks a Jolt character in
circles, sprints, stops, jumps and looks around with a gamepad.

The published link is 50 ms each way (100 ms RTT), 0-10 ms jitter, 2% loss, 1% of datagrams
held back by 30 ms (reordered), and 0.5% duplicated. On it, a session stays within these bounds:

| Bound | Limit |
|---|---|
| Frames any client spent disconnected | 0 |
| Reconnects | 0 |
| Position corrections per client per second | ≤ 1.0 |
| 99th-percentile prediction error, every client, every frame | ≤ 0.25 m |
| Client vs server position after everyone stops (3 s) | ≤ 0.05 m |
| Resident memory growth over the run | ≤ 64 MB |
| 99th-percentile server frame time | ≤ 8 ms |
| Malformed or over-limit payloads seen by the server | 0 |

CI runs a 45-second soak on Linux (`ctest -R gamut_net_soak_short`). The 30-minute run is
recorded below and repeated when networking changes:

```
python3 tools/net/soak.py --soak build/dev/bin/gamut_net_soak --minutes 30 --out docs/perf/net_soak_30min.json
```

## Results

30 minutes, 2027-01-01, Debug build, 2-core Linux sandbox, four clients, proxy defaults (50 ms each way, 10 ms jitter, 2 % loss, 1 % reordered by 30 ms, 0.5 % duplicated, seed 7). Raw data: [perf/net_soak_30min.json](perf/net_soak_30min.json).

| Measure | Value | Bound |
|---|---|---|
| Frames stepped | 107,998 | - |
| Disconnected frames, reconnects | 0, 0 | 0 |
| Position corrections per client per second | 0.244 | 1 |
| p50 / p99 prediction error | 0.0076 m / 0.0097 m | p99 0.25 m |
| Final client-server gap | 0.0087 m | 0.05 m |
| Resident memory growth | 4.6 MB | 64 MB |
| Server frame p99 | 1.58 ms | 8 ms |
| Highest RTT | 133.6 ms | - |
| Velocity corrections, input holds, merges | 305, 47, 3 | - |
| Datagrams to the server: received, dropped, reordered, duplicated | 453,097; 8,953; 4,460; 2,301 | - |
| Datagrams to clients: received, dropped, reordered, duplicated | 238,408; 4,762; 2,336; 1,168 | - |
