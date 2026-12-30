# Changelog

All notable changes to this project are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses
[semantic versioning](https://semver.org/).

## [Unreleased]

### Fixed

- PDF/A-1 runs that cannot convert RGB content to the CMYK output intent now
  fail with `RGB_UNDER_CMYK_P1` and suggest PDF/A-2b, instead of a PDF/X error
  that pointed to PDF/X-3 or X-4.
- The web converter runs engine 1.4.1; it had been serving 1.3.0.
- PDF/UA-2 output keeps an existing structure tree that already passes the
  machine checks instead of always replacing it with a generated one.
- A title kept only in the XMP metadata, as in PDF 2.0 files, is carried over
  instead of becoming "Untitled document".
- Recognized text keeps its letters: a ToUnicode range that starts at U+0000,
  as in the hidden text layers most OCR programs write, lost all of its codes
  to U+FFFD; now only the first one goes.

### Added

- Press fixes: color curves, snapping near colors to a set, thin fills as
  lines, process colors as DeviceN, hems, punch holes, color bars and ink
  names placed on the page as it is seen.
- Web converter: colour conversion to CMYK, grayscale or sRGB, a plain-PDF
  target with a PDF version choice, and a document language for PDF/UA.
- Web preflight: a Colour group (grey, sRGB, spot colours to CMYK, ink limits,
  midtones); fix-only presets no longer also convert to PDF/A-2b.
- The browser and `kura-pdf-wasm` say up front that they carry no fonts for
  non-Latin scripts, so such text in an unembedded font becomes an image there.

## [1.4.1] - 2026-11-08

### Fixed

- Chinese, Japanese and Korean text in an unembedded font with a Unicode map
  but no CJK ordering is now set in the bundled Noto CJK fonts instead of
  rasterizing the page.
- Docs: the HTTP API reads `password` from the `X-Password` header or a form
  field, never from the URL; the JSON printed by each `kura tool` is described
  correctly.

## [1.4.0] - 2026-11-08

### Added

- Colour conversion through the HTTP API and both npm packages: `convertColors`
  (`cmyk`, `gray`, `rgb` or an ICC profile), `intent`, `convertObjects`,
  `keepSpots`, `noBpc`, `grayToK`, `rgbGrayToK`, `inkLimit` and `deviceLink`,
  matching the CLI flags. A PDF/X-4 can now be made fully CMYK with a press
  profile as its output intent from any of them.
- The colour conversion flags are documented in the CLI reference.
- Check mode matches veraPDF: the same verdict on all 2,694 files of the
  veraPDF test corpus and on a failing and a passing test file for every veraPDF
  rule at every PDF/A level and at PDF/UA-1 and UA-2, including the ISO 32005
  structure rules for UA-2.
- PDF/X, PDF/E and PDF/VT checks aligned with an independent industry checker,
  following the ISO standard where the two differ.
- Substitute fonts for about 50 scripts (Noto, SIL OFL) and for Chinese,
  Japanese and Korean, shaped with HarfBuzz.
- Adobe's predefined CJK CMaps and CID-to-Unicode tables (BSD-3-Clause).
- Twelve ICC profiles made by Kura (Dot Gain 10-30%, Gray Gamma 1.8 and 2.2,
  ProPhoto RGB, Lab D50, PCS XYZ, Flat XYZ, Black & White), shipped with every
  build; `--icc-folder` and the system colour folders are searched for named
  profiles.
- Release archives, the Docker image and the native npm packages now also ship
  the 25 third-party profiles whose terms allow redistribution (22 Adobe bundle
  profiles, SWOP 2006, ISO Coated v2, sRGB), listed in
  `pdfa-engine/third_party/icc/SHIP`.
- Overprint flattening (`ink.flatten_overprint`), ink limits and tone curves in
  colour conversion presets; 685 bundled presets.
- `--level none` with `--pdf-version` to apply a preset without a standard; the
  npm packages and the HTTP API accept level `none` and `pdfVersion`.
- Public conformance results on 4,860 real-world PDFs at all 20 levels, with
  the scripts to reproduce them (`conformance/`).
- Complete user documentation: every CLI flag, `kura tool` job and environment
  variable; the `kura-wasm` flag subset; the npm options that differ between the
  two packages; the full profile format (`shapes`, `convert`, `colors`, plan
  steps, variable scripts); the C API's newer fields; every refusal code; and a
  new Issue codes page explaining every code a report can contain.

### Changed

- A named colour profile that cannot be found is refused with
  `ICC_PROFILE_MISSING` instead of silently replaced by the built-in CMYK
  profile.
- PDF/X conversion keeps LZW-compressed streams by re-encoding them instead of
  emptying them.

### Fixed

- Many conversion fixes found by the conformance run: indexed images in PDF/A-1
  colour conversion, inherited page resources in transparency detection,
  PDF/UA-2 structure destinations on outlines, JPEG 2000 images reached only
  through the structure tree, inline images inside patterns and Type 3 glyphs.

## [1.3.0] - 2026-11-06

### Changed

- The self-hosted HTTP service is now a single native program, `kura-server`,
  instead of a Node.js script. The API, its responses and its settings are
  unchanged; the Docker image no longer contains Node.js.

### Added

- The self-hosted service can spread work over several machines: `coordinator`
  keeps a queue on disk that survives restarts, takes jobs from the HTTP API and
  from watched folders, hands them to `worker` machines, retries jobs whose
  worker drops out, can reuse identical results (`dedupe=true`), and shows a
  status page at `/status`. `serve --coordinator` forwards a front end's jobs.

- Every finding now carries a severity (info, warning, error) and the pages it
  concerns, in the CLI JSON, the WebAssembly result and the C API. Passes that
  work page by page attribute their findings to that page; profile hits and the
  analysis census carry their page lists.
- The C API reaches the rest of the engine: `issues` and `analysis` on the
  result, `preflight_profile`, `analyze`, `font_folders`, `ocr_pages`,
  `image_max_ppi`, `raster_dpi`, `rasterize_all_pages`, `outline_fonts`,
  `linearize`, `embed_source`, the output-condition info and registry and
  `vt_records` on the options, plus `kura_verify_password` and
  `kura_read_invoice`. A C smoke test (`-DPDFA_BUILD_SDK_SMOKE=ON`) exercises
  every entry point.
- `checkInvoice` and `loadFontFromFolder` moved into the core so the CLI, the
  C API and the WebAssembly build share one implementation.

- Building or checking a MINIMUM or BASIC WL hybrid invoice now reports
  `EINVOICE_PROFILE_LIMITED`: the file is valid, but the German mandate does
  not accept those profiles as e-invoices.
- The CLI's output path is optional: left out, the result is written next to
  the input as `<input>.<level>.pdf` (`-ua` appended with `--ua`), and the
  report carries an `output` field with the path.

### Changed

- Preflight profiles are JSON documents built from a published catalogue of
  checks and fixes, each with named settings; the catalogue is listed in full
  in `pdfa-engine/docs/profile-checks.md` and on the docs site. Profiles can
  also carry variables (`--var name=value`), a `convert` section that picks the
  target standard, and a plan that runs checks and fixes step by step.
- Profile results report `CHECK_HIT` for findings, `CHECK_NOT_EVALUATED` for
  conditions that could not be answered for a file, `PROFILE_INVALID` and
  `PROFILE_EMPTY` for profile problems, `PROFILE_TARGET` and `VARIABLE_SET`
  for the convert section and variables, `FIX_SCHEDULED`, `FIX_DONE`,
  `FIX_NOT_NEEDED` and `FIX_UNKNOWN` for repairs, and `ICC_PROFILE_MISSING`
  for a named ICC profile that was not found. Plans report `PLAN_STEP`,
  `PLAN_STEP_FAILED` and `PLAN_NO_CONVERSION`.
- HTML stamps read the document and its pages from `window.kura` and stamp
  each page through `kura.onPages` and `kura.printPages`.
- Bookmarks come from JSON or from the document's headings
  (`--bookmarks <json|headings>`).

## [1.2.0] - 2026-08-29

### Added

- `kura-pdf` on npm is now the native engine for Node.js: the binary arrives
  through `@bentopdf/kura-pdf-linux-x64`, `@bentopdf/kura-pdf-darwin-arm64`
  or `@bentopdf/kura-pdf-win32-x64`, runs in a subprocess per call, and the
  `kura` command is the native CLI with every flag, signing and OCR included.
  The API adds `sign`, `ocr`, `ocrEngine`, `fontFolder`, `timeoutMs` and
  `binaryPath()`.
- The npm packages are published by CI with provenance through npm's trusted
  publishing; no publishing token exists anywhere.

### Changed

- The WebAssembly build moved to `kura-pdf-wasm`, with the same API and a
  `kura-wasm` command.
- The converter's level menu shows the plain standard names, and the preflight
  page lives at `/preflight`.

## [1.1.0] - 2026-08-28

First tri-platform release: native CLI, C library and WebAssembly module,
covering 25 conversion targets across PDF/A, PDF/UA, PDF/X, PDF/E and PDF/VT,
with e-invoice, signing and OCR support.

### Added

- Self-hosting: a Docker image that serves the converter and preflight pages
  and an HTTP API on the native engine, with a compose file, optional
  bearer-token authentication, upload, concurrency and time limits, and a
  `/healthz` endpoint; the same image is the CLI when given arguments.
- `kura --verify-password`, which reports whether a password opens a file
  without converting it.
- Self-contained Linux, Windows and macOS binaries built and checked in CI:
  every conversion runs with no shared library beyond the operating system's.

- The `kura-pdf` npm package: the engine compiled to WebAssembly with a
  buffer-based API and a `kura` command that mirrors the native CLI.
- A documentation site under `docs/`, and the demo site restyled to match the
  rest of BentoPDF.
- A reproducible robustness benchmark, `make bench`, over public corpora with every
  file's origin and SHA-256 recorded, reported in `benchmark.md` with a veraPDF-verified
  sample of the outputs.
- A preflight library of 396 profiles written by BentoPDF from the Ghent Workgroup
  2022 specifications, the ISO standards and prepress practice, generated from
  one script, with readable property and built-in names in the JSON dialect.
- `verifyPassword` in the WebAssembly module and the npm package, and locked
  files on the demo site show an Unlock box on their own card, with the shared
  password on the right for batches that use one.
- `kura --help` and `-h`, and a documented exit-status contract: 0 ok, 1 check
  found findings, 2 input rejected, 3 timeout, 64 usage error.
- Release automation: tagged builds for Linux, Windows and macOS, the
  WebAssembly module, a Docker image and the npm package, each with checksums.
- CodeQL, dependency updates, a CLA check and container scanning in CI.

### Fixed

- The self-contained Linux binary crashed on its first rendering call: the
  rendering library's objects used a relocation format the distribution's
  linker did not understand, so its code was linked without relocations. They
  now use standard relocations.
- The Windows build did not compile, called a time function that Windows lacks,
  and lost the symbols of assembly-built members of the rendering library while
  isolating them from the engine's own libraries; the isolation now rewrites
  the symbol tables itself and rebuilds the archive with the linker's librarian.
- The conversion watchdog was one timer for the whole process, so a batch of
  many documents tripped it; it now covers each document separately.
- The Docker image copied a gitignored qpdf source tree and could not build from
  a clean clone; it now downloads a pinned release.
- `--image-max-ppi` accepted negative and non-numeric values.
- Malformed font width arrays, preflight profiles and ToUnicode maps could make
  conversion run forever; all three are now bounded.
- Tiling patterns and Type 3 glyph procedures were emptied during PDF/X-1a
  colour conversion.
- Overprint and knockout fixups wrote their graphics state between an
  operator's operands and the operator, discarding text.
- Shading patterns carrying transparency were invisible to the transparency
  scanner, so PDF/A-1 output could claim conformance it did not have.
- Values lifted from an input's XMP were written back unescaped and unvalidated.
- A declared `/Trapped true` was overwritten with false on every PDF/X
  conversion.
- Numbers were emitted through the C locale, so a German host produced
  `612,00` inside content streams.
- Hidden optional-content layers were made visible instead of discarded when a
  profile asked for layers to be flattened.
- A checked checkbox was rewritten to its off state when its appearance stream
  was normalized.
- Text render modes 4 to 7 lost their clipping path when text was outlined.
- Lab colour was converted as if it were RGB.
- Signing a document that already carried a `/Contents <hex>` string could
  overwrite the wrong one.
- Enrolling an unlisted attachment rebuilt the embedded-file name tree from the
  root node only, dropping every attachment held in a `/Kids` subtree.
- PDF/UA-2 structure destinations all resolved to the document element.
- A failed JPEG 2000 decode left a stale alpha buffer that a later image could
  read past the end of.
- A 64-bit JPEG 2000 box length wrapped its own bounds check.
- The CLI watchdog exited with status 0 on timeout; it now exits 3.
- An OCR image path containing a quote character broke the tesseract command
  line.
- `version()` in the WebAssembly build reported the engine's old internal name.
- Finding texts listed at most eight pages, eight spot colourants or four page
  sizes and then an ellipsis; every one is now listed, with consecutive pages
  shown as ranges.
- Five source files relied on standard headers reaching them through other
  includes, so GCC could not build `fonts_glyph.cpp`.

### Changed

- The preflight engine is split into parsing, event model, scanning, evaluation
  and fixup units, and every recursion and size cap is named in one header.
- PDFium is detected automatically; a build without it configures cleanly.
- The Linux release build is one script, `scripts/linux-static.sh`, shared by
  CI and the Docker image, and the caches of every expensive build step are
  saved as soon as that step finishes.
