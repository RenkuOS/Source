<!-- SPDX-License-Identifier: MIT -->

# ThorVG 1.1.4 (minimal subset)

Vendored from <https://github.com/thorvg/thorvg> at tag `v1.1.4` for the SVG
data translator. The files are unmodified; `config.h` is the configuration
that upstream generates with Meson.

Only the common code, the CPU renderer, the raw loader, and the SVG loader are
included. Threads, SIMD, file I/O, extra image loaders, and the font loaders
are disabled, so external image and font files are ignored and `<text>` does
not render.

ThorVG is under the MIT license, see `LICENSE`. `tvgSwRle.cpp` also contains
code of the FreeType Project under the FreeType License (FTL), which that file
quotes in full. It asks for a credit, which the settings view gives.
