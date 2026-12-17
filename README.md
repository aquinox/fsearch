# FSearch Everything

FSearch Everything is based on **[FSearch](https://github.com/cboxdoerfer/fsearch) by Christian Boxdörfer**. FSearch
does the hard part: the index, instant results as you type, regular expressions, wildcards and filters. All credit for
that goes to him. FSearch Everything adds what users of Everything (voidtools) on Windows tend to miss, like a thumbnail
view and Everything's search syntax.

It is **not made or supported by the FSearch author**, so please report problems
[here](https://github.com/aquinox/fsearch-everything/issues) and not to FSearch. If you like the search engine
underneath, consider [supporting Christian Boxdörfer](https://github.com/sponsors/cboxdoerfer).

## Download

Debian packages are on the [Releases](https://github.com/aquinox/fsearch-everything/releases) page:

- `fsearch-everything_..._mint22_amd64.deb` for Linux Mint 22 and Ubuntu 24.04
- `fsearch-everything_..._mint27_amd64.deb` for Linux Mint 27 and Ubuntu 26.04

Distributions based on these Ubuntu versions can use the same packages.

- It installs as its own program, *FSearch Everything* (command `fsearch-everything`), next to the official FSearch.
  FSearch doesn't need to be installed.
- On its first start it imports FSearch's settings, database and recent searches, if there are any. FSearch itself is
  left as it is. Without them it starts with an empty database and an *Add folders* button.
- It replaces the earlier unofficial `fsearch` builds from this repository (1:0.3+aquinox1 to 7). If one of those is
  running in the background, quit it with Ctrl+Q before installing.

The code is on the `aquinox` branch; `master` follows FSearch.

## What it adds to FSearch

- **Largest folders at the top:** when sorting by size or date, folders and files are sorted together instead of
  listing every file before the first folder (Preferences > Interface > "Folders in results").
- **Largest / newest first:** the first click on Size or Date Modified sorts descending.
- **Keeps running in the background** when the window is closed, so it opens instantly and the database stays up
  to date. Quit with Ctrl+Q. New `--background` option and a "Start in the background when I log in" setting.
- **New folders are monitored** for changes by default.
- **Parallel scanning:** folders on different disks are scanned at the same time, and on SSDs several folders at
  once. Spinning disks are read one folder at a time, in the order the entries are stored on disk.
- **Quick rescans:** rescans after launch and on schedule only read the folders that changed since the previous
  scan; everything else comes from the database. A large drive gets read completely once, after that a rescan
  mostly costs one check per folder. *Update Database* still reads everything (a file overwritten in place in an
  unchanged folder is the one thing a quick rescan can't see). FAT/exFAT drives and network folders are always
  read in full. Can be turned off under Preferences > Interface. Changing the settings of a folder (e.g.
  monitoring) also no longer causes a full rescan.
- **Mount All Drives** (File menu, or the drive button in the header menu): Linux only mounts a USB drive when it
  gets plugged in, so drives that were connected at boot stay invisible until you click them in the file manager.
  This mounts all of them at once (external drives and memory cards, not internal disks). With *Mount all external
  drives when FSearch Everything starts* (Preferences > Interface) it happens automatically, before the database is updated.
  Drives that get mounted or unmounted while it runs trigger a quick rescan of the folders they belong to.
- **Everything's search syntax:** `*.jpg date:2025` (pictures of 2025, in any order), `date:mrt2025`,
  `date:15-3-2025`, `date:>2024`, `jpg|png`, `size:gigantic`, `size:>1.5gb`, `startwith:IMG`, `endwith:.mov`,
  `wfn:`, `infolder:`, `zip:`, `exe:`, `pic:`, `video:`, `folder:`. Field names work in any case. Dutch works too:
  `datum:vorigjaar`, `map:`, `foto:`, `date:vandaag`, `date:afgelopen2weken`.
- **Thumbnails instead of the list:** the button next to the filter, View > Small / Medium / Large / Extra Large
  Thumbnails, or Ctrl+Shift+1...4 like in Everything (Ctrl+Shift+6 back to the list). Ctrl + mouse wheel changes the
  size. Works for pictures, camera RAW files (ARW, DNG, CR2, NEF, RAF, RW2, ... using the preview the camera stores in
  the file), and videos (with `ffmpegthumbnailer` installed, also Insta360/GoPro/DJI files). The file's icon is shown
  until its thumbnail is ready. Thumbnails are kept in `~/.cache/fsearch-everything/thumbnails`; Preferences > Interface can
  remove the ones not viewed for a number of days and clear them all.
- **JPEGs in a locked-down helper:** JPEG photos, and the JPEG previews in RAW files, are read by a small helper
  program that locks itself down with seccomp before it reads anything. It can't open files, start programs or use the
  network, so a JPEG made to exploit a bug in the decoder can't reach your files, even though thumbnails get made for
  files you never opened. It reads big photos at a reduced size (1/8 to 8/8, whatever the thumbnail needs), which keeps
  them fast: on Ubuntu 26.04 / Linux Mint 27 about six times faster than through the system's image library.
- **Recent searches and undo:** click the magnifying glass in the search field (or press Alt+Down) for your last
  searches; Ctrl+Z / Ctrl+Y undo and redo changes in the search field, a word at a time. How many searches are kept
  is set under Preferences > Search (0 keeps none).
- **Dutch translation** for everything this fork adds.
- **Drag and drop:** drag selected results from the Name column into other applications. Drags in the other
  columns still select with a rubber band.
- **Ctrl+C in the search field** copies the selected results when no text is selected, so you can search, press
  Ctrl+C and paste in the file manager.

The Debian package raises the inotify/fanotify watch limits (only ever raises them), so large folder trees can be
monitored completely.

## Building

Same requirements as FSearch (GTK 3.24, GLib 2.60, PCRE2, ICU), plus cairo and gdk-pixbuf:

```
meson setup build
meson compile -C build
meson test -C build
```

`dpkg-buildpackage -b -us -uc` builds the Debian package for the system it runs on.

## License

GPL-2.0-or-later, like FSearch. See [LICENSE](LICENSE).

## About FSearch

FSearch's own README, wiki and downloads: <https://github.com/cboxdoerfer/fsearch>. The search syntax described in its
[wiki](https://github.com/cboxdoerfer/fsearch/wiki/Search-syntax) works in FSearch Everything too.
