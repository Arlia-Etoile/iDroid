# iDroid Documentation

Developer and technical documentation for iDroid.

## Documents

- [Architecture & layout](architecture.md) — how `ikernel`, the Android app, firmware
  preparation (`fwprep`), and the panel/audio links work, plus the full repository layout.
- [Layered architecture](layers.md) — the layers that let iDroid run on hosts other than
  Android (substrate, `ikernel` core, device model, host links, host backend), what is
  replaceable in each, and the contracts between them:
  [substrate](contracts/substrate.md) (what `ikernel` requires of Linux),
  [platform interface](contracts/platform.md) (the split inside `ikernel`),
  [host links](contracts/links.md) and the [GPU pipeline](contracts/gpu.md).
- [Building & staging](building.md) — build toolchains, building every component, deploying
  from a computer (`scripts/demo.sh`), and host-side `work/` firmware paths.
- [visionOS on one display](visionos.md) — firmware and graphics requirements,
  touch and mouse controls, and how to check guest interaction.
- [Development & debugging](development.md) — `IDROID_TARGET` (`shell`, `app` or
  `local`), running tests, `ikernel` CLI options, `tools/panel.py`, `fwprep data`/`cache`
  workflows, and common debugging pitfalls.
- [PACGA without a signal](pacga.md) — how `ikernel` rewrites the shared cache's trapping
  `pacga` to stubs on cores without pointer authentication.
- [GPU engineering notes](gpu/README.md) — deep-dive investigations and Vulkan driver
  workarounds (for GPU architecture, build, tests, and benchmarks, see
  [gpu/README.md](../gpu/README.md)).

## Top-level project files

- [README.md](../README.md) — user-facing overview, demo, requirements, and quick start.
- [AGENTS.md](../AGENTS.md) — concise entry point and progressive-disclosure guide for
  coding agents.
- [KNOWN-ISSUES.md](../KNOWN-ISSUES.md) — known user-facing issues, device requirements, and
  GPU support status.
- [CONTRIBUTING.md](../CONTRIBUTING.md) — license headers, DCO sign-off, and clean-room
  rules.
- [TRADEMARKS.md](../TRADEMARKS.md) — rules for using the iDroid name and logo.
