# simula-libs

Libraries for Simula programs, compiled with
[simc](https://github.com/torstei/simula-rs) or
[GNU cim](https://www.gnu.org/software/cim/).

| library | contents | needs |
|---|---|---|
| `settools` | elements and containers: sequences, sets, stacks, bags, tables | |
| `utilities` | text and number helpers, scanning, prompting, command-line arguments | |
| `windowtools` | windows, drawing, buttons, input items and events | SDL3, cairo, Pango |

`settools`, `utilities` and `windowtools` provide the programming interface of
WindowTools, the Simula window package Bjørn Kirkerud wrote at the Department
of Informatics, University of Oslo, in the late 1980s and 1990s, so that
programs written for it compile and run unchanged.  They are an independent
implementation: no WindowTools code is used.  Their display core
(`windowtools/core.c`) is called simwin.

## Building

```sh
make                 # every library whose dependencies are found, with cim
make check           # build, then run each library's test programs
make check SIMC=simc # the same with simc
```

The modules and C objects go into `build/`.  A program names the libraries
it uses with `external class settools;` and so on, and is compiled with
`simc -I <simula-libs>/build` or `cim -L<simula-libs>/build`, linking the C
objects and system libraries of those libraries: `build/util.o` for
`utilities`; `build/core.o`, `build/util.o` and SDL3, cairo and Pango for
`windowtools`.  The `check` target in the Makefile shows the commands.

`windowtools` is built only where `pkg-config` finds `sdl3` and
`pangocairo`.  Its tests run against an offscreen display, driven by scripts
of input events (`SIMWIN_SCRIPT`).  Its C core calls back into Simula
through `cim-callback.h`: cim installs it; with simc the Makefile writes
simc's own into `build/`.

CI builds everything with simc, from simula-rs' apt repository, and runs the
tests; cim needs the fork with `cim-callback.h`, so it is not on the
runners.

## Layout

Each library has a directory of its own, holding its modules, its C code and
its test programs in `tests/`.  A test program `NAME.sim` must print
`NAME.expected`, reading `NAME.input` or running `NAME.script` if present.

## Licence

These libraries are free software, distributed under the GNU General Public
License, version 2 or (at your option) any later version.  See `COPYING`.
