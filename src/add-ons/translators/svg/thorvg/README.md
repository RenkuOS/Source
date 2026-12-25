<!-- SPDX-License-Identifier: MIT -->

# ThorVG 1.1.4 (minimal subset)

Vendored from <https://github.com/thorvg/thorvg> at tag `v1.1.4` for the SVG
data translator. `config.h` is the configuration that upstream generates with
Meson.

Only the common code, the CPU renderer, the raw loader, and the SVG loader are
included. Threads, SIMD, file I/O, extra image loaders, and the font loaders
are disabled, so external image and font files are ignored. `<text>` is drawn
with the fonts of the system, see `SVGText.cpp`.

Without thread support, ThorVG's own locks do nothing, and it keeps global
state, as do the limits below. A program must never use it from two threads at
the same time: hold one lock from `Initializer::init()` and setting
`svgNodeBudget` until `Initializer::term()`. `SVGCore::Render()` does this.

ThorVG is under the MIT license, see `LICENSE`. `tvgSwRle.cpp` also contains
code of the FreeType Project under the FreeType License (FTL), which that file
quotes in full. It asks for a credit, which the settings view gives.

Local changes relative to upstream:

- SPDX identifiers were added to the source files.
- `src/modules/svg`: `svgNodeBudget` limits how many nodes a document can
  expand to. Without it, a document of 2 kB can use up all memory. Steps
  through lists count as well (`svgVisit()`, 256 for one node), as many
  references in a large document took minutes, and so do copies of dashes,
  gradient stops, names, and text (`svgCopy()`, 64 bytes for one node). The
  data of paths, polygons, and embedded images counts each time that it is
  copied for another node or drawn, but not when it is read.
- `src/renderer/tvgInitializer.cpp`: `deadlinePassed()` is true 30 seconds
  after `Initializer::init()`. Parsing and drawing both stop then. `init()`
  counts its calls only after nothing can throw anymore.
- `src/modules/svg` and `src/renderer/tvgText.h`: text without a font, and a
  document that draws nothing and has no size, used uninitialized memory.
- `src/modules/svg`: fonts in a document (`@font-face`) are ignored.
- `src/modules/svg`: embedded images are copied instead of looked up in a list
  of all images, and `src/renderer/tvgLoader.h` counts references to a loader
  in 32 bits. With 16 bits, it was freed while in use.
- `src/modules/svg`: `SvgDepth` limits nesting to 100 levels. Nodes are handled
  recursively, and Tracker renders thumbnails in a thread with a stack of
  256 kB.
- `src/modules/svg`: an arc with a radius of more than 10,000 times its length
  is a line, clip paths and masks have to be of that type, and broken documents
  no longer append text to a node of another type or use a missing root.
- `src/renderer/cpu_engine`: points are clamped to 524288 pixels from the
  origin, as the fixed point math overflowed beyond that, and strokes with
  points that are not finite are skipped. A path is drawn with at most 100,000
  dashes. A long path with short dashes used up all memory or never ended.
- `src/renderer/cpu_engine`: a stroked curve is split at most 1,024 times, as
  parts far from the origin never got small enough, and its buffer grows by
  half. A blur is not wider than four times the row that it is applied to.
- `src/renderer/tvgLoaderMgr.cpp`: `svgFontLoader` makes the loader of a font by
  its name, in which the SVG loader puts the weight and style as well.
- `src/modules/svg`: `font-size`, `font-family`, `font-style`, and `font` are
  properties like all others, so they work in CSS, `style`, and groups. The runs
  of a text are placed together: `text-anchor` is that of the whole line, and
  spaces between runs stay. Bold text has a font of its own instead of an
  outline, and text can have a stroke. Characters can be given by their number.
- `src/renderer/cpu_engine/tvgSwRenderer.cpp`: the size of a layer is calculated
  in 64 bits. All layers together take at most 1 GiB, and a document draws at
  most 8 Gi pixels, where an effect counts eight times. Beyond that, or after
  the 30 seconds, it throws `std::length_error`. The surface of the canvas is remembered, as an exception
  can leave a layer as the active one, which was then freed twice.
- `src/renderer/cpu_engine/tvgSwRle.cpp`: parts of a line outside the picture
  are no longer walked pixel by pixel, for every band. They are skipped, or
  drawn as a vertical line when they are to the left or right of it.
- An array, buffer, or pointer is only changed after the allocation of its new
  memory succeeded. Upstream frees the old memory or sets the new size first,
  which `std::bad_alloc` turned into a double free or a write outside a block.
- `src/common/tvgStr.cpp` no longer reads INF and NAN, clamps numbers to 1e9
  and exponents to 100, and `src/common/tvgMath.cpp` measures curves with a relative error, and
  splits them at most ten times.
  The renderer did not end on such values, or overflowed the stack.
- `src/common/tvgStr.cpp`: `duplicate()` no longer measures all of the text that
  follows the part it copies.
- `src/common/tvgCompressor.cpp` indexes the base64 table with an unsigned
  value. Bytes above 127 read outside the table.
- `src/common/tvgAllocator.h` throws `std::bad_alloc` when an allocation
  fails. Upstream returns null, which its callers do not check.
- `noexcept` was removed from the API and its implementation, so that the
  exception reaches `SVGCore::Render()` instead of ending the process.
