# atdecc-control docs

Start with the repository [README](../README.md).

## Guides

- [DESIGN.md](DESIGN.md) — the modules, what each depends on, how a value
  moves between a device, the model and a browser, and the web UI's
  WebSocket messages
- [TOOLS.md](TOOLS.md) — every command-line tool and its options,
  including the widget bridge and the bench tools
- [OPERATIONS.md](OPERATIONS.md) — building the deb, deploying to a
  Raspberry Pi, running the proxies and the widget bridge service, live
  verification
- [DATA.md](DATA.md) — where the folded schema data comes from and how
  ctest keeps it in step with the captures

Release notes are in the statusbar umbrella repository, under
`docs/releases/` (`../docs/releases/` in an umbrella checkout).

## History

- [history/PLAN.md](history/PLAN.md) — the design and implementation plan
  of August and September 2026 (milestones M0–M8, the widget bridge, the
  nadia proxy). Finished; kept because the source comments cite its
  section numbers.
