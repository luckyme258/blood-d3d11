# Third-party notices

## Blood UI

Copyright (c) 2026 Anomaly. MIT License.

Reference revision: Blood **v0.0.25**, commit
`427981f4d5a53da52eaa1f70b75170bd23c2de46`, package `pkg/ui`
(<https://github.com/anomalyco/blood/tree/427981f4d5a53da52eaa1f70b75170bd23c2de46/pkg/ui>).

This repository does not vendor the `ui` package and does not redistribute the Blood
runtime, runner, authority or any other package. It ships one renderer plus the headers
it needs.

To put this backend into a Blood tree, two files are added and two anchors change:

- add `pkg/ui/win/d3d11_win.c` and `pkg/ui/win/shaders_sm5.h`;
- in `pkg/ui/package.blood`, `win/d3d12_win.c` becomes `win/d3d11_win.c` and the `d3d12`
  library entry becomes `d3d11`.

`pkg/ui/win/ui_win.h` is upstream's own header and is not replaced. It is read on every
release so the renderer stays in step with it, and `verify/reference.lock` records both
its hash and the declaration counts seen at each revision.

## Files derived from upstream Blood UI

- `src/win/d3d11_win.c` - the D3D11 renderer, ported from upstream's
  `pkg/ui/win/d3d12_win.c`.
- `src/shaders_sm5.h` - SM 5.0 bytecode generated from upstream's
  `pkg/ui/win/shaders.hlsl` by `tools/gen_shaders.c`.
- `src/win/ui_win.h` - a trimmed copy of upstream's `pkg/ui/win/ui_win.h`, kept in step
  with each release and used only to build the `verify/` programs. It is never copied
  into a Blood tree.
- `src/ui_host_abi.h`, `src/ui_host_abi_gen.h`, `src/ui_clips.h`,
  `src/mac/ui_types.h` - host ABI and type headers that mirror upstream `pkg/ui`
  declarations.

## Original to this repository

`src/win/crash_auto.c`, `src/win/crash_dump*`, `verify/`, `tools/`, `docs/` and the
READMEs. These are MIT licensed; see `LICENSE`.

## Checking the reference

```
python tools/check_reference.py --tree <blood-checkout>/pkg/ui
```

It re-checks the two anchors, the two added files and their hashes against
`verify/reference.lock`, reports whether `ui_win.h` still matches the reference revision,
and lists any declaration drift in that header.
