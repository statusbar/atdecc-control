# atdecc-control

An IEEE 1722.1 controller and companion entities built on the statusbar
libraries.

- `statusbar-widget-bridge` finds every entity on the network and shows
  its controls, selectors, matrices, gPTP state and stream connections in
  a browser, over IPv4 and IPv6. It can connect and disconnect streams.
  The statusbar Pi 5 image installs it as `statusbar-widget-bridge.service`
  and serves the UI on port 80. On a Mac, `statusbar-widget-bridge-agent`
  runs it as a launchd agent, bound to loopback.
- Device proxies present a non-AVB DSP device's control points as 1722.1
  descriptors. The `controlplane` data model under them has no AVB
  dependency.

Build core, crypto, audio and avb first (each with its own
`local-build.sh`), then run `./local-build.sh`. In an umbrella
checkout, `../scripts/container-build.sh atdecc-control` makes the .deb.

There is no authentication, so run it on an isolated control network (see
[Security](#security)).

Read next:

- [docs/TOOLS.md](docs/TOOLS.md): the tools and their options;
- [docs/OPERATIONS.md](docs/OPERATIONS.md): deploying and running them;
- [docs/DESIGN.md](docs/DESIGN.md): the modules and the web UI's messages.

## Docs

The full list is in [docs/README.md](docs/README.md):

- [docs/DESIGN.md](docs/DESIGN.md) — how the modules fit together, and the
  WebSocket messages of the web UI
- [docs/TOOLS.md](docs/TOOLS.md) — command-line tool reference
- [docs/OPERATIONS.md](docs/OPERATIONS.md) — building the deb, deploying
  to a Raspberry Pi on the AVB segment, restart discipline, live
  verification
- [docs/DATA.md](docs/DATA.md) — provenance of the folded schema data
  (captures, fold layers, LIVE_DRIFT, per-model meter banks, gates)

Release notes are in the statusbar umbrella repository, under
`docs/releases/` (`../docs/releases/` in an umbrella checkout).

## Layout

| module | role |
| --- | --- |
| `statusbar/controlplane` | core data model incl. the AEM binding adaptor — no AVB dependency, ever |
| `statusbar/controlplane_devices` | the two device text protocols (galaxy ASCII, nadia), folded device schemas, device mirrors |
| `statusbar/galaxy_proxy` | the galaxy proxy entity, its generated AEM model, its tools |
| `statusbar/nadia_proxy` | the nadia proxy entity and its AEM model, generated from the loaded design |
| `statusbar/widget_bridge` | the web control surface (HTTP + WebSocket bridge to every entity) and its reference web app |
| `statusbar/controlplane_tools` | mirror and scene tools for the two device protocols |
| `python/galaxy`, `captures/` | the scripts and device captures the galaxy schema data is folded from (see DATA.md) |

More in [docs/DESIGN.md](docs/DESIGN.md).

## Building

Depends on `statusbar-core` and `statusbar-avb` (`statusbar-crypto` and
`statusbar-audio` arrive transitively via avb's package config). Build each
dependency standalone first (each repo has its own `local-build.sh`), then:

```sh
./local-build.sh
```

The script resolves sibling dependency build dirs automatically — this repo
is designed to sit beside the statusbar umbrella checkout's packages, so
`../core/build`, `../crypto/build`, `../audio/build` and `../avb/build` are
the expected locations. Override any of them with `STATUSBAR_<DEP>_DIR` or an
explicit `-Dstatusbar-<dep>_DIR=...`. Dropped into the umbrella checkout as
`atdecc-control/`, it is also discovered and built by the umbrella's
aggregate build and container package builds.

`local-build.sh` runs the unit tests (`ctest -LE functional`), then the
functional tests, which open real sockets (`ctest -L functional`). Both
count. `STATUSBAR_SKIP_FUNCTIONAL_TESTS=1` leaves the second run out on a
host that cannot run them.

## Security

The proxies and the widget bridge carry no authentication: anyone who can
reach the bridge's HTTP/WebSocket port, or send AECP on the segment, can
change device state. Run them on an isolated control network. On a
computer that is also on other networks, give the bridge `--listen
loopback` so only that computer reaches it. The Pi 5
image serves the bridge on port 80 on every address; build the image with
`--no-web-ui` to leave it out, and reach a bridge from outside the control
network through an ssh tunnel, as OPERATIONS.md describes.

## Supported devices

- `statusbar-galaxy-proxy` mirrors a DSP processor that speaks a line-based
  ASCII control protocol on TCP port 25003 (three models, `--model`).
- `statusbar-nadia-cp-proxy` mirrors a mixer engine's text-command
  protocol on TCP port 28034; its model follows the loaded design's
  channel counts.

Both serve a 1722.1 entity of their own beside the device; see
[docs/DESIGN.md](docs/DESIGN.md#companion-entities-galaxy_proxy-nadia_proxy).

## Trademarks and affiliation

Meyer Sound, Galileo, GALAXY, Nadia, LCS and Compass are trademarks of
Meyer Sound Laboratories, Inc. This project is independent work: it is not
affiliated with, endorsed by or supported by Meyer Sound. The GALAXY
protocol handling follows Meyer's published programming guide; the Nadia
text-command handling was derived from observing a live Core. The device
captures under `captures/` were recorded from a venue's GALAXY 816 with its
owner's permission.

## License

MIT — see [LICENSE](LICENSE).
