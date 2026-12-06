# DocViewingProbe (W0 prototype for D24)

Question: can iSolver open `.isol` solutions with `DocumentGroup(viewing:)` without SwiftUI/AppKit reading
or mapping the (100 MB – several GB) body before the C++ loader runs? `run_probe.sh <work dir>` builds a
minimal document-based app, writes a 1 GiB `.isol` and a 256 MiB positive control with `F_NOCACHE`, opens
each through Launch Services (`open -a`), and logs disk bytes read (`ri_diskio_bytesread`), physical
footprint and bytes mapped from `.isol` files at `init(configuration:)` and 2 s after the window appears.

Result on macOS 26.7.3 (25G342), Swift 6.4, Mac16,8, 2026-12-05:

| File | Stage | Disk read | Mapped .isol | Footprint | t |
|---|---|---|---|---|---|
| big.isol (1 GiB) | init(configuration:) | 0 B | 0 B | 16.3 MB | 0.13 s |
| big.isol (1 GiB) | window + 2 s | 4 KB | 0 B | 22.9 MB | 2.2 s |
| control.isol (256 MiB, contents touched) | init(configuration:) | 268,435,456 B | 268,451,840 B | 16.9 MB | 0.45 s |

The body is neither read nor mapped unless `configuration.file.regularFileContents` is accessed (the
control shows the measurement catches a real read: exactly 256 MiB read, the file mapped by `FileWrapper`).
Conclusion recorded in gui.md D24: use `DocumentGroup(viewing:)`; the document's `init` never touches
`regularFileContents`; the view takes `FileDocumentConfiguration.fileURL` and calls `probe_solution` /
`solution_open` off the main actor.
