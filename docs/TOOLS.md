# Tool reference

All tools install to `/usr/local/bin` from the deb (or build into
`build/statusbar/*/`). Addresses accept the device's `@N` alias form
wherever noted.

## statusbar-galaxy-namespace (`controlplane_devices`)

Offline namespace inspection — no device needed.

```
statusbar-galaxy-namespace              path list (handle order)
statusbar-galaxy-namespace --describe   the full `?` describe response
```

The describe response carries the folded live metadata (ranges, units,
enum lists, aliases, device names, defaults) and parses as both a
Python literal and a JavaScript expression.

## statusbar-galaxy-mirror (`controlplane_tools`)

Live GALAXY state dump and watch over ASCII.

```
statusbar-galaxy-mirror <host> [--port n] [--throttle ms]
    (default)             dump every category: path<TAB>value + reconciliation
    --watch <pattern>     subscribe and stream updates
    --describe <pattern>  raw `?` describe response
    --get <pattern>       raw response lines for one get      (accepts @N)
    --set <path> <value>  set one point, print the echo
```

`<host>` may be IPv4, IPv6 (link-local with `%iface`), or mDNS
(`mslg-gx-<model>-<serial>.local`). Patterns pass through to the
device's server-side regex engine.

## statusbar-nadia-mirror (`controlplane_tools`)

Live Nadia CP (Meyer LCS Core) state dump and watch over the Core
text-command port (28034). Read-only unless `--set`/`--raw` is given.

```
statusbar-nadia-mirror <host> [--port n]
    --shape k=v,...       design channel counts: inputs, buses, outputs,
                          listens, vgroups, bands
    --discover [--max n]  probe the counts by read-only gets of the
                          per-channel address points; prints the shape
    (default)             get every pattern: path<TAB>value + reconciliation
    --watch               subscribe to every pattern and stream updates
    --get <addresses>     raw response lines, command form ("input 1-8 level")
    --set <path> <value>  set one point (canonical path), print the echo
    --raw <line>          send one command line verbatim
```

Uses the text-command port only.

## statusbar-galaxy-scene (`controlplane_tools`)

Scene authoring: offline against the schema, or live via the mirror.
Scene files bind to GALAXY paths, never handles. Selection patterns use
the schema grammar (`*` any segment, `#` numeric) or a single `@N`.

```
--author <scene> <pattern...>       from schema defaults (writable scalars)
--validate <scene>                  offline matched/missing/unmatched report
--capture <scene> --host <h> [...]  capture live values
--diff <scene> --host <h>           list drift vs the scene
--recall <scene> --host <h>         set every differing value, settle, re-verify
```

## statusbar-galaxy-proxy (`galaxy_proxy`)

The companion ATDECC entity. See OPERATIONS.md for deployment.

```
statusbar-galaxy-proxy <galaxy-host> <galaxy-entity-id> <interface>
    [--port n] [--throttle ms] [--model GX-408|GX-816|GX-816-AES3]
    [--ping-quiet ms] [--ping-timeout ms]
```

Northbound: ADP advertisement, full AEM descriptor service (1121
descriptors from the generated blob), SET/GET_CONTROL, SET_MATRIX
region writes, snapshot recall via the active-snapshot-id control,
unsolicited notifications. Southbound: ASCII dump + subscription
mirror; controller SETs become `/path='value'` sets with echo
suppression. The proxy's AVB_INTERFACE descriptor and GET_AVB_INFO
mirror the real GALAXY's own 1722.1 state (statusbar-avb
`AvbInfoMirror`: it reads the GALAXY's AVB_INTERFACE descriptors,
registers for its unsolicited notifications and polls its
GET_AVB_INFO), so a controller — the widget bridge included — sees
the GALAXY's gPTP port, grandmaster and MSRP domain through the proxy,
never the Pi's.

Southbound liveness: after `--ping-quiet` ms (default 10000) without a
byte from the device the proxy sends a describe of
`/status/model_string` — a request the device always answers and whose
reply the mirror ignores, so nothing is re-reported northbound. If
nothing at all arrives within `--ping-timeout` ms more (default 5000)
the link is declared lost and the proxy reconnects on its own, every
5 s until the device is back, then re-requests the full state and
re-subscribes; northbound service continues on the last mirrored
state meanwhile. Kernel TCP keepalive (15 s idle, 3 × 5 s probes) is
enabled on the connection as a backstop. `--ping-quiet 0` disables
the application-level check. This exists because a repatch that moves
the device to another segment, or a device power cycle, leaves a TCP
connection that is never written to looking established forever (a
production site,
2026-10-13: four days of stale state until a manual restart).

## statusbar-nadia-cp-proxy (`nadia_proxy`)

The Nadia CP (Meyer LCS Core) companion ATDECC entity: every control
point of the loaded mixer design as an AEM CONTROL
([history/PLAN.md](history/PLAN.md) §13).

```
statusbar-nadia-cp-proxy <nadia-host> <nadia-entity-id> <interface>
    [--port n] (--shape inputs=N,buses=N,outputs=N,listens=N,vgroups=N,bands=N
               | --discover [--max n])
    [--ping-quiet ms] [--ping-timeout ms]
```

The AEM model is generated from the design's channel counts at
startup — give them with `--shape`, or `--discover` counts them with
read-only gets on a throwaway connection first. Refuses to start when
the design has no channels or the derived entity id is already live.
Northbound: ADP, generated descriptor service (a CONTROL_BLOCK per
strip, crosspoints as chunked CONTROL_ARRAY rows), GET/SET_CONTROL
served from / translated through the mirror, unsolicited
notifications. Southbound: `get` + `subscribe` of every catalogue
pattern on the text-command port (28034); controller
SETs become `set <address> = <value>` with echo suppression. As with
the GALAXY proxy, AVB_INTERFACE and GET_AVB_INFO mirror the Nadia's
own 1722.1 state over the wire, not the Pi host's. Southbound liveness
works as for the GALAXY proxy (same flags and defaults); the ping is a
`get` of the system level tagged `liveness`, which the Core answers
whether or not the design populates it, and the proxy drops the tagged
reply instead of treating it as a control report.

## statusbar-galaxy-aem (`galaxy_proxy`)

Writes the galaxy proxy's generated model as a `.aem` blob, or prints
its descriptor counts and binding coverage.

```
statusbar-galaxy-aem <out.aem>    write the blob
statusbar-galaxy-aem --summary    print the counts, write nothing
```

The blob is what `statusbar-widget-bridge --offline` serves.

## statusbar-aem-control (statusbar-avb repo)

Generic CONTROL GET/SET against any ATDECC entity: reads the CONTROL
descriptor to learn the value format first.

```
statusbar-aem-control --interface=eth0 \
  --target-entity-id=70:b3:d5:ed:c2:00:c8:f0 \
  --descriptor-index=N [--set=v1,v2,...]
```

Entity ids use the colon-separated EUI-64 form.

## statusbar-atdecc-monitor (statusbar-avb repo)

ADP/AEM/ACMP monitor; `--enumerate --target=0x...` walks a full
descriptor tree headless (the M5/crawl acceptance tool).

## statusbar-galaxy-model-verify (`galaxy_proxy`)

Live model-store round trip against a running proxy (run on the Pi —
needs L2 access and cap_net_raw/root):

```
statusbar-galaxy-model-verify <interface> <entity-id-hex> <store-dir>
```

Crawls the full descriptor tree over AECP (configuration-driven walk),
persists the raw wire bytes into a nanoavb AemModelStore, and verifies:
wire fingerprint == locally generated fingerprint (per-unit fields
canonicalized), every descriptor loads back byte-identical from the
stored blob, and the derived symbol table and listing are present. On
an identity mismatch it still persists the crawl and names the
differing descriptors with delta offsets — this is what caught the
MATRIX/MATRIX_SIGNAL trailer-truncation serving bugs (avb 05cd61e,
08d2fe14).

The crawl walks the configuration's descriptor_counts and also chases
each LOCALE's STRINGS range through `base_strings` — real devices (the
GALAXY, JOYNED interfaces) count only the LOCALE, so without the chase
a stored model's localized names would dangle.

With `--nadia <shape>` (the k=v,... form the proxy logs) or
`--nadia-discover <nadia-host>` (probe the shape from the Nadia's own
text port, exactly as the proxy's `--discover` does) the identity gate
compares against the regenerated nadia-cp model instead of the galaxy
one — proxy and gate then derive from the same live design.

With `--foreign` the generated-model identity gate is skipped: use it
against a device that is not the proxy (the real GALAXY itself) to
exercise the store's vendor-neutral byte-exactness — live-verified
against the Q1's own 78-descriptor model, stored beside the proxy's in
the same fingerprint-keyed directory.

## statusbar-widget-bridge (`widget_bridge`)

    statusbar-widget-bridge <interface> [--port n] [--listen any|loopback|<address>]
        [--manifest path | --no-site] [--backend raw|avb] [--controller-id 0x...]
        [--max-connections n] [--max-outbox-octets n] [--max-descriptors-per-type n]
        [--max-descriptors-per-configuration n] [--max-streams-per-entity n]
    statusbar-widget-bridge --offline <blob.aem> [--port n] [--listen ...] [--manifest path]
    statusbar-widget-bridge --offline-store <dir> <fingerprint> [...]
    statusbar-widget-bridge --offline-galaxy [GX-408|GX-816|GX-816-AES3] [...]

The web control surface: runs a statusbar ATDECC controller on
`<interface>`, serves HTTP with the WS subprotocol
`statusbar.widgets.v1` on `/ws`, and projects every discovered entity's
CONTROL, SIGNAL_SELECTOR, and MATRIX descriptors as live widgets. The
design and the WS messages are in [DESIGN.md](DESIGN.md#the-web-ui-widget_bridge).
The statusbar Pi 5 image runs it as `statusbar-widget-bridge.service`
on port 80, and on a Mac `statusbar-widget-bridge-agent` runs it as a
launchd agent (see OPERATIONS.md for both).

| Option | Default | Meaning |
|---|---|---|
| `<interface>` | — | network interface for the ATDECC control plane; not given in offline mode |
| `--port n` | `8080` | HTTP and WebSocket port, 1 to 65535 |
| `--listen any\|loopback\|<address>` | `any` | the address listened on: `any` is every address of the host, `loopback` is `127.0.0.1`, and a numeric IPv4 or IPv6 address is that one address |
| `--manifest path` | the installed site | static site manifest; without it the reference site is served where the package installed it |
| `--no-site` | — | serve only `/ws`; not together with `--manifest` |
| `--backend raw\|avb` | `avb` on macOS, `raw` elsewhere | `raw` runs statusbar's own controller on a raw L2 socket (needs CAP_NET_RAW or root); `avb` uses the macOS AVB framework and exists only there |
| `--controller-id 0x...` | `0x70B3D5EDC2100001` | this controller's entity ID, in hex; give each bridge on one network its own |
| `--offline <blob.aem>` | — | no network: serve the model in a `.aem` descriptor image |
| `--offline-store <dir> <fp>` | — | no network: serve the model stored under fingerprint `<fp>` in a model store |
| `--offline-galaxy [model]` | `GX-816` | no network: serve the generated galaxy proxy model, plus the scene endpoints |
| `--max-connections n` | `4096` | stream connections known at once |
| `--max-outbox-octets n` | `4194304` | octets of messages that wait for one browser, 65536 or more |
| `--max-descriptors-per-type n` | `60000` | descriptors of one type read of one entity |
| `--max-descriptors-per-configuration n` | `100000` | descriptors read of one entity's configuration |
| `--max-streams-per-entity n` | `256` | stream inputs, and stream outputs, kept of one entity |

What a network or a browser asks for past one of these limits is refused
and counted, and what the bridge already has stays as it is. An entity
with more descriptors than the limits allow is shown with those that were
read, and a line on stderr says so. A browser that falls further behind
than `--max-outbox-octets` misses messages, and is told how many once it
has read the rest; reloading the page brings it up to date.

With `--listen any`, the default, the server listens on every address
of the host. Where a new IPv6 socket also takes IPv4 connections (on
Linux, the default `net.ipv6.bindv6only=0`), it binds the IPv6 wildcard
`[::]`, so browsers reach it by IPv4, by IPv6 and by IPv6 link-local
address, and a `.local` name that resolves to IPv6 first works too.
Where it cannot, or the host has no IPv6, it binds `0.0.0.0`. The start
line says which:

    widget bridge on eth0: http://[::]:8080/  ws://[::]:8080/ws (every address)

The bridge has no authentication, so on a computer that is also on
other networks (a laptop with Wi-Fi) give it `--listen loopback`. Only a
browser on the same computer then reaches it, at `http://127.0.0.1:8080/`:

    widget bridge on en7: http://127.0.0.1:8080/  ws://127.0.0.1:8080/ws

A numeric address binds that one address, for a host with a separate
control network. An IPv6 link-local address takes its interface as
`fe80::1%eth0`. A host name is not looked up: `--listen localhost` is a
bad command line.

Without `--manifest` the bridge serves the reference site from where
the package installed it
(`<prefix>/share/statusbar-atdecc-control/widget-bridge-site/manifest.toml`,
the prefix being the one the build was configured with). A bridge run
from a build directory with nothing installed finds no site and says
`No site: only /ws is served`; name the one in the source tree with
`--manifest statusbar/widget_bridge/site/manifest.toml`.

The bridge takes up to 16 HTTP connections at once and request bodies up
to 1 MiB (a full scene is about 100 KiB). Ctrl-C (SIGINT or SIGTERM)
stops it. It exits with status 2 on a bad command line and 1 when the
manifest, the backend, the offline model or the address and port cannot
be opened.

What the widgets show:

- linear controls as sliders with unit suffixes (two-state ones,
  including the AEM 0/255 convention, as toggles; small discrete
  integer grids — and anything the label provider enumerates, with the
  device's own enum labels — as selects);
- numeric selector controls and SIGNAL_SELECTORs as selects (mode
  selectors labeled INPUT_MODE_* on galaxy models);
- array controls as read-only meter banks (live bars, dB peak text;
  Kelvin temperatures display as Celsius);
- MATRIX descriptors as crosspoint heat grids with labeled rows,
  output headers, and click-to-set cells;
- UTF8 as read-only text; everything else listed as opaque.

At connect the bridge sweeps every control's live value,
so widgets show the device's actual state, not authored defaults. SETs
round-trip through AECP (the confirming broadcast comes from the
device's response); other controllers' changes arrive as unsolicited
notifications and fan out to every connected client.
Stream connections (both views over one store): a matrix of talker
outputs across and listener inputs down, and a list per listener input
for narrow screens, chosen by width or by hand. The bridge sends every
built entity's STREAM_INPUTs and STREAM_OUTPUTs (`stream`) and every
connection it learns of from any controller's ACMP traffic or its own
GET_RX_STATE probes (`connection`, `unconnected`); a browser asks
`connect` or `disconnect` with a `req` id and gets a `result`. A cell
or choice shows whether the talker output fits the listener input now,
fits once the listener's format is set to one it lists (the bridge
sends SET_STREAM_FORMAT, then CONNECT_RX), or does not fit (AM824 and
AAF "up to" channel counts are read as such). One request at a time per
listener input; disconnecting asks first, since nothing is acquired. A
connection to a talker that has gone stays shown, as a Milan listener
stays bound to it. `hello` carries `"connections": true`.
Each entity's clock domains are shown as a "Clock source" row, above the
gPTP panel: a select of the sources the domain lists, set to the one in
force, or plain text when there is only one. A change made by another
controller shows too. Picking a source sends SET_CLOCK_SOURCE at once;
audio through the entity can break while it changes over.
Each entity's AVB_INTERFACE descriptors are shown as a gPTP panel —
the authored port identity plus the live GET_AVB_INFO state
(grandmaster, AS-capable/gPTP/SRP/link flags, propagation delay, MSRP
mappings), polled and taken from unsolicited pushes; all of it is what
the entity reports over 1722.1.
`--manifest statusbar/widget_bridge/site/manifest.toml` serves the
built-in single-file reference app at `/` (installed copies live under
`share/statusbar-atdecc-control/widget-bridge-site/`).

The deb's postinst grants the tool `cap_net_raw,cap_net_admin`, so the
raw backend runs without root.

Offline — no interface, no network, no capabilities:

```
statusbar-widget-bridge --offline <blob.aem>            any .aem image
statusbar-widget-bridge --offline-store <dir> <fp>      an M7 model-store entry
statusbar-widget-bridge --offline-galaxy [GX-816|...]   the generated model
```

The same widget UI against an in-process model: SETs persist in RAM
for the life of the process and fan out to every connected browser.
Point --offline-store at a statusbar-galaxy-model-verify store to
browse a captured device's model with no hardware (capture a real
device into a store with `statusbar-galaxy-model-verify --foreign`).

`--offline-galaxy` also serves the scene endpoints,
speaking the same M7 scene format as statusbar-galaxy-scene:

```
curl http://host:8091/scene/capture > venue.scene
curl -X POST --data-binary @venue.scene http://host:8091/scene/recall
```

Capture writes every writable point (controls, matrix crosspoints,
mode selectors) as `/path<TAB>value` lines; recall applies a scene
through the model's own SET paths, answers `recall: matched N applied
N read-only N failed N missing N`, and refreshes every connected
browser. The web UI shows "capture scene" / "recall scene" buttons in
the header whenever the endpoints exist (the hello frame advertises
them), so the whole loop works without curl. Author a scene offline
in the web UI, capture it, and recall it onto the live device later
with `statusbar-galaxy-scene --recall`.


## statusbar-widget-bridge-agent (macOS)

    statusbar-widget-bridge-agent install <interface> [bridge options]
    statusbar-widget-bridge-agent uninstall
    statusbar-widget-bridge-agent status
    statusbar-widget-bridge-agent print <interface> [bridge options]

Runs `statusbar-widget-bridge` as a launchd agent of the user who is
logged in, so the web control surface starts at login and is started
again if it stops. It is installed on a Mac only.

| Command | What it does |
|---|---|
| `install <interface> [options]` | writes `~/Library/LaunchAgents/com.statusbar.widget-bridge.plist` and loads it; an agent already installed is stopped and replaced |
| `uninstall` | stops the agent and removes the file |
| `status` | says whether the file is installed and whether launchd has it loaded |
| `print <interface> [options]` | writes the property list to standard output and changes nothing |

The options after the interface are the bridge's own and are passed to
it as given. When none of them is `--listen`, the agent adds
`--listen loopback`. The bridge's output goes to
`~/Library/Logs/statusbar-widget-bridge.log`. launchd waits 10 seconds
before it starts a bridge that stopped, so a bridge that cannot start
(an interface that is not there, a port in use) writes one error to the
log every 10 seconds until the agent is uninstalled or the cause is
gone.

To move the bridge to another interface or change an option, run
`install` again; the page in the browser then needs a reload. launchd
answers a stop before the agent is gone, so `install` and `uninstall`
wait, up to 10 seconds, until it is. The steps for a Mac, and what to
look at when the page does not come up, are in
[OPERATIONS.md](OPERATIONS.md#widget-bridge-on-a-mac).

## Bench tools (`controlplane`)

Two benchmarks back the data model's design with numbers, and run as
ctest regression gates. They are built in `build/statusbar/controlplane/`
and are not installed by the deb. `cmake --build build --target
run-all-benches` runs both.

Each takes one optional argument, `--check`. Without it the tool prints
its timings and exits 0. With it, the tool also enforces a bound and
exits 1 when the bound is missed; the timing bounds apply only to an
optimized build (`NDEBUG`), so a Debug build prints
`CHECK SKIPPED (unoptimized build)` and passes as a smoke test.

### statusbar-controlplane-fanout-bench

    statusbar-controlplane-fanout-bench [--check]

Change fan-out: 10,624 control points, 64 subscribers of 256 points
each, 20,000 random changes. It times marking each change and draining
one tick three ways: a comparator plus `std::set` per subscriber (the
older design), a raw dense-handle bitset (the reference), and the real
`controlplane::Instance` with `tick()`. `--check` fails when the
Instance's drain takes more than 10 times the raw bitset's, or a mark
costs more than 100 ns. ctest runs it as
`statusbar/controlplane/fanout_bench_check`.

### statusbar-controlplane-select-bench

    statusbar-controlplane-select-bench [--check]

Pattern selection over a synthetic address space of about 10,000 paths
(`/input/N/...` and `/output/N/...` with EQ bands): `std::regex`
construction and scan, a linear selector scan, a raw trie walk, a
`std::map` point lookup, and the real `controlplane::PathAdaptor`. It
always fails when `resolve_pattern("/input/#/gain")` finds the wrong
number of points; `--check` also fails when that call takes more than
10 µs. ctest runs it as `statusbar/controlplane/select_bench_check`.
