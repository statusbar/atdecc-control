# Design

How atdecc-control is put together today: the modules, what each one
depends on, how a value moves between a device, the model and a browser,
and the WebSocket messages of the web UI.

The detailed reasoning (dense handles, fan-out timing, the AEM model for
each device, model fingerprints, scenes) is in the plan the code was built
from, [history/PLAN.md](history/PLAN.md). Source comments cite it by
section ("PLAN §4.4"). Where it and this page disagree, this page and the
code are current.

## Modules

```
statusbar/
  controlplane/          the data model; depends on core's container module only
  controlplane_devices/  device text protocols, schemas, mirrors; + core net
  galaxy_proxy/          companion entity for a DSP processor; + avb
  nadia_proxy/           companion entity for a mixer engine; + avb
  controlplane_tools/    command-line tools over the two device protocols
  widget_bridge/         the 1722.1 controller with a web UI; + avb, core http
    site/                the single-file web app and its manifest
python/galaxy/           scripts that build and check the folded schema data
captures/                the device captures the schema data is folded from
```

| Module | Library target | Depends on |
|---|---|---|
| `controlplane` | `statusbar-controlplane` | core `container` |
| `controlplane_devices` | `statusbar-controlplane_devices` | `controlplane`, core `net` |
| `galaxy_proxy` | `statusbar-galaxy_proxy` | `controlplane_devices`, avb `avb_entity`, `nanoavb` |
| `nadia_proxy` | `statusbar-nadia_proxy` | `controlplane_devices`, avb `avb_entity`, `nanoavb` |
| `controlplane_tools` | `statusbar-controlplane_tools` (header only) | `controlplane`, `controlplane_devices` |
| `widget_bridge` | `statusbar-widget_bridge` | `galaxy_proxy`, avb `atdecc`, `atdecc_tools`, `avtp`, `nanoavb`, core `http`, `net` |

`controlplane` never depends on statusbar-avb, so it can sit inside a
device that has no AVB stack, and its tests stay fast. The AEM binding
(`controlplane_aem_binding.hpp`, AEM tuples to handles) lives inside it and
uses no avb headers; the `.aem` blob and model-store code that does speak
1722.1 is in avb's `nanoavb` module. (The plan's separate
`controlplane_aem/` directory was never made.)

## The data model (`controlplane`)

- **Handles.** Every control point of a model has a dense
  `ControlPointId` (a `uint32_t`), given in a fixed walk order so it is
  the same on every run and every machine.
- **Model and Instance.** A `Model` is static and shared: types, ranges,
  defaults, read-only flags, one per entity model. An `Instance` holds the
  live values of one device (desired, reported, version). In the entity
  role a local set is the truth; in the controller or proxy role a local
  set writes *desired* and the device's answer writes *reported*. One
  thread owns the writes; any thread may read through a per-handle
  seqlock.
- **Selectors** are bitsets over the handle space. Subscriptions, write
  permission and scene contents are all selectors.
- **Subscriptions** take a selector, a throttle and a refresh period;
  `tick()` hands each subscriber the set of handles that changed.
- **Addresses** are indexes into the handle space, never the identity.
  `PathAdaptor` resolves slash paths and patterns (`*` any segment, `#`
  a number) through a trie of interned segments; the AEM binding resolves
  (configuration, descriptor type, descriptor index, value index).
- **Scenes** are a selector plus values, stored by address so a scene
  file outlives a regenerated model. Recall is a masked write; a diff is
  a bitwise AND and a value compare. Deployment reports matched, missing
  and unmatched points.

Two bench tools keep the core's performance claims honest (see
[TOOLS.md](TOOLS.md#bench-tools-controlplane)).

## Device side (`controlplane_devices`)

Each supported device has three parts:

- a **text protocol** codec and TCP client: `galaxy_ascii` and
  `galaxy_client` (port 25003), `nadia_ascii` (text-command port 28034);
- a **schema**, the device's namespace as a model: `galaxy_schema`
  (9766 points, generated from the device's programming guide and folded
  with live describe data, see [DATA.md](DATA.md)) and `nadia_schema`
  (built from a control-point catalogue times the loaded design's channel
  counts, which `nadia_discover` can probe read-only);
- a **mirror** that feeds the device's value reports into an `Instance`
  in the controller role, so the device is always the authority, and
  reconciles what the device reports against the schema.

The clients watch their own connection: a quiet device is pinged, a
silent one is dropped and reconnected every 5 s, and the full state is
asked for again. TCP keepalive is a backstop.

## Companion entities (`galaxy_proxy`, `nadia_proxy`)

Each proxy is a 1722.1 entity of its own beside a device that has no
1722.1 control model:

- It advertises its **own entity ID**, derived from the device's (the
  low 24 bits of the device's ID under a fixed prefix), with
  `association_id` naming the device. It refuses to start if that ID is
  already on the network.
- Its AEM model is **generated** from the schema: CONTROL, CONTROL_BLOCK,
  MATRIX, MATRIX_SIGNAL and SIGNAL_SELECTOR descriptors (galaxy), or
  CONTROL and CONTROL_BLOCK with chunked crosspoint rows (nadia). It has
  no streams. Its `entity_model_id` changes whenever the generation does,
  so controllers do not keep a stale cached model.
- It **mirrors, never forwards.** A controller's SET is checked against
  the served format, stored, and sent to the device as a text command
  unless the device already reports that value (which also stops a
  set-echo-set loop). Device reports update the entity's controls and go
  out as unsolicited notifications.
- Its AVB_INTERFACE descriptor and GET_AVB_INFO answer mirror the
  device's own 1722.1 state, read over the network, so a controller sees
  the device's gPTP and SRP state, never the host's.
- When the device goes away, the proxy keeps serving the last mirrored
  state and reconnects on its own.

## The web UI (`widget_bridge`)

```
browser -- HTTP GET (site manifest) --+
browser -- WS "statusbar.widgets.v1" -+-- WidgetBridge
                                      |     http::HttpServer   (Pollable)
                                      |     ControllerService  (Pollable)
AVB network -- ADP/AECP/ACMP ---------+     widget registry + ConnectionModel
```

Everything runs on one reactor thread: the tool's loop is
`reactor.poll_once()` then `bridge.pump(now)`. The `ControllerService` is
the network controller (raw L2 sockets, or the platform's AVB framework on
macOS), or, in offline mode, an in-process model served from a `.aem`
blob, a model-store entry or the generated galaxy model.

For every entity it discovers, the bridge crawls the descriptors and turns
each CONTROL, SIGNAL_SELECTOR and MATRIX into a widget, reads every live
value once, then follows unsolicited notifications. Each AVB_INTERFACE
becomes a gPTP panel fed by GET_AVB_INFO. The `ConnectionModel` keeps each
entity's stream inputs and outputs and which talker output each listener
input takes, learned from any controller's ACMP traffic and from its own
GET_RX_STATE probes. SETs are checked against the widget spec, and the
value shown is the one the device confirms.

By default the server binds every IPv6 and IPv4 address when the host
allows an IPv6 socket to take IPv4 too, and 0.0.0.0 otherwise. `--listen`
names one address instead: `loopback`, or a numeric address.

### WebSocket messages

One flat JSON object per text frame, with an `op` field. Entity IDs and
other 64-bit values travel as `"0x…"` strings.

Server to browser:

| op | carries |
|---|---|
| `hello` | `version`, `entities`, `connections: true`, and `scenes: true` when the scene endpoints exist |
| `entity` | entity ID, name, model |
| `widget` | one widget spec (sliders, toggles, selects with `options`/`labels`, meter banks, matrices with `width`/`height`/`rows`, text) |
| `groups` | for an entity with more than 512 widgets: the widget groups and their sizes, sent in numbered chunks, in place of the specs |
| `entity_done` | the entity's specs are all sent |
| `value` | a control's values: a GET result, a SET confirmation or an unsolicited change |
| `interface` | one AVB_INTERFACE: its authored gPTP port settings |
| `avb_info` | the live GET_AVB_INFO answer for an interface |
| `clock` | one CLOCK_DOMAIN: `domain`, `name`, `source` (the CLOCK_SOURCE index in force), and the sources it lists as `source_ids` and `source_names` |
| `stream` | one STREAM_INPUT or STREAM_OUTPUT: `entity`, `dir`, `uid`, `name`, `format`, `kind`, `formats` |
| `connection` | a listener input takes a talker output: `talker`, `t_uid`, `listener`, `l_uid` |
| `unconnected` | a listener input takes nothing: `listener`, `l_uid` |
| `result` | the answer to a `connect` or `disconnect`: `req`, `ok`, `text` |
| `departed` | an entity left the network |
| `error` | a request failed, with the request's context and the reason |

Browser to server:

| op | does |
|---|---|
| `get`, `set` | read or write a control (`entity`, `control`, `d`, `values`; a matrix cell is named with `at`) |
| `rename` | SET_NAME on the widget's descriptor; `""` restores the authored name |
| `refresh` | replay every entity to this browser |
| `open`, `close` | start or stop the widgets of one group of a large entity |
| `set_clock` | SET_CLOCK_SOURCE: `entity`, `domain` and `source`, one of the domain's `source_ids` |
| `connect`, `disconnect` | connect or disconnect a listener input (`talker`, `t_uid`, `listener`, `l_uid`, `req`) |

A widget is named by entity, `control` and `d`: `d` is absent for a
CONTROL, `"sel"` for a SIGNAL_SELECTOR and `"mx"` for a MATRIX.

A `connect` sends SET_STREAM_FORMAT to the listener first when its current
format does not fit the talker's but one of its listed formats does, then
CONNECT_RX. One request at a time per listener input.

A `set_clock` is answered with a `clock` carrying the source in force. When
the entity refuses, or does not answer, an `error` comes first and the
`clock` has the source as it was. The bridge reads GET_CLOCK_SOURCE when it
has registered for notifications and every five seconds after that, since
some devices tell nobody of a change.

### HTTP endpoints

- `/ws`, the WebSocket above;
- the static site from `--manifest`, or the installed reference site
  when the option is not given (the reference app at `/`); none with
  `--no-site`;
- with `--offline-galaxy` only, `GET /scene/capture` and
  `POST /scene/recall`.
