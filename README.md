# simwin

Window programming for Simula with [GNU cim](https://www.gnu.org/software/cim/),
on SDL3, cairo and Pango.

simwin provides the programming interface of WindowTools, the Simula window
package Bjørn Kirkerud wrote at the Department of Informatics, University of
Oslo, in the late 1980s and 1990s, so that programs written for it compile and
run unchanged.  It is an independent implementation: no WindowTools code is
used.

The interface is provided by three modules, as in the original distribution:

- `settools` -- elements and containers (sequences, sets, stacks, bags, tables)
- `utilities` -- text and number helpers
- `windowtools` -- windows, drawing, buttons, input items and events

## Licence

simwin is free software, distributed under the GNU General Public License,
version 2 or (at your option) any later version.  See `COPYING`.
