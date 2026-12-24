<!-- SPDX-License-Identifier: MIT -->
# PDFium for the PDF translator and printer

`build-pdfium.sh` builds `pdfium_devel`, a package with
[PDFium](https://pdfium.googlesource.com/pdfium/) as a static library and its
headers. The build links it into `libpdfium.so`, which is in the image once for
the PDF translator and the "Save as PDF" printer; the package is not. PDFium
is too large to be in this tree (about 200,000 lines, without what it depends
on), and no package repository has it.

The script fetches the source by commit hash from Google's servers, builds it
with RenkuOS's cross compiler, and packs it. JavaScript, XFA, Skia, and the
Rust code are left out. FreeType, ICU, libpng, libjpeg-turbo, and zlib are
those of the system.

## Building

The "PDFium package" workflow does this, started by hand. By hand on Linux,
with `ninja` and `python3`, in the generated directory of an x86_64 build:

    jam -q '<build>package' PNGTranslator JPEGTranslator app_server
    ../3rdparty/pdfium/build-pdfium.sh . \
        /tools/cross-tools-x86_64/bin/x86_64-unknown-haiku- /tmp/pdfium

The jam targets are there for the headers of the libraries, which jam extracts.

## Publishing

The build downloads the package from the `firmware-mirror` release of
RenkuOS/Source, like other files that no package repository has. A maintainer
uploads it there; `build/jam/BuildFeatures` names the file and its SHA-256. Never
replace a file there: raise `revision` in the script instead.

To check a published package, build it, and compare `develop/lib/libpdfium.a`
of both. That file is the same in every build of the same source; the package
around it is not.

## Updating

Take the commit of a newer `chromium/<number>` branch of PDFium, and the
revisions that its `DEPS` names. The script stops when they do not match.
Security fixes for PDFium arrive with Chrome's releases.

## Origin

The files in `gn`, the script, and the patches come from the R5 Operating
System (`distro/pdfium` of r5-operating-system/r5os, MIT), except
`pdfium-export-static.patch`. Each file names its source.
