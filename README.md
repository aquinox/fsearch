![Build Status](https://github.com/cboxdoerfer/fsearch/actions/workflows/build_test.yml/badge.svg)
[![Translation status](https://hosted.weblate.org/widgets/fsearch/-/svg-badge.svg)](https://hosted.weblate.org/engage/fsearch/?utm_source=widget)

FSearch is a fast file search utility, inspired by Everything Search Engine. It's written in C and based on GTK3.

* For bug reports and feature requests please use the issue tracker: <https://github.com/cboxdoerfer/fsearch/issues>
* For discussions and questions about FSearch use the discussion
  forum: <https://github.com/cboxdoerfer/fsearch/discussions>
* For everything else related to FSearch you can talk to me on Matrix: <https://matrix.to/#/#fsearch:matrix.org>

![](https://raw.githubusercontent.com/cboxdoerfer/fsearch/master/data/screenshots/02-main_window_menubar.png)
![](https://raw.githubusercontent.com/cboxdoerfer/fsearch/master/data/screenshots/01-main_window_headerbar.png)

## Unofficial aquinox build

This fork adds a few features on top of the FSearch development version. It is **not made or supported by the
FSearch author**, so please don't report problems with this build upstream.
Downloads are on the [Releases](https://github.com/aquinox/fsearch/releases) page (Debian package for Ubuntu 24.04 /
Linux Mint 22). The changes live on the `aquinox` branch; `master` follows upstream.

What's different from upstream:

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
  drives when FSearch starts* (Preferences > Interface) it happens automatically, before the database is updated.
  Drives that get mounted or unmounted while FSearch runs trigger a quick rescan of the folders they belong to.
- **Everything's search syntax:** `*.jpg date:2025` (pictures of 2025, in any order), `date:mrt2025`,
  `date:15-3-2025`, `date:>2024`, `jpg|png`, `size:gigantic`, `size:>1.5gb`, `startwith:IMG`, `endwith:.mov`,
  `wfn:`, `infolder:`, `zip:`, `exe:`, `pic:`, `video:`, `folder:`. Field names work in any case. Dutch works too:
  `datum:vorigjaar`, `map:`, `foto:`, `date:vandaag`, `date:afgelopen2weken`.
- **Thumbnails instead of the list:** the button next to the filter, View > Small / Medium / Large / Extra Large
  Thumbnails, or Ctrl+Shift+1...4 like in Everything (Ctrl+Shift+6 back to the list). Ctrl + mouse wheel changes the
  size. Works for pictures, camera RAW files (ARW, DNG, CR2, NEF, RAF, RW2, ... using the preview the camera stores in
  the file), and videos (with `ffmpegthumbnailer` installed, also Insta360/GoPro/DJI files). The file's icon is shown
  until its thumbnail is ready. Thumbnails are kept in `~/.cache/fsearch/thumbnails`; Preferences > Interface can
  remove the ones not viewed for a number of days and clear them all.
- **Recent searches and undo:** click the magnifying glass in the search field (or press Alt+Down) for your last
  searches; Ctrl+Z / Ctrl+Y undo and redo changes in the search field, a word at a time. How many searches are kept
  is set under Preferences > Search (0 keeps none).
- **Dutch translation** for everything this build adds.
- **Drag and drop:** drag selected results from the Name column into other applications. Drags in the other
  columns still select with a rubber band.
- **Ctrl+C in the search field** copies the selected results when no text is selected, so you can search, press
  Ctrl+C and paste in the file manager.

The Debian package raises the inotify/fanotify watch limits (only ever raises them) so large folder trees can be
monitored completely, and uses epoch 1 so it installs over other FSearch packages and isn't replaced by their
updates. To go back to the official version, remove this package first.

## Features

- Instant (as you type) results
- [Advanced search syntax](https://github.com/cboxdoerfer/fsearch/wiki/Search-syntax)
- Wildcard support
- RegEx support
- Filter support (only search for files, folders or everything)
- Include and exclude specific folders to be indexed
- Ability to exclude certain files/folders from index using wildcard expressions
- Fast sort by filename, path, size or modification time
- Customizable interface (e.g., switch between traditional UI with menubar and client-side decorations)

## Requirements

- GTK 3.24
- GLib 2.60
- glibc 2.19 or musl 1.1.15 (other C standard libraries might work too, those are just the ones I verified)
- PCRE2 (libpcre2) 10.21
- ICU 4.4

## Download

It is recommended to install FSearch from one of the **Stable** packages, unless you know what you're doing.

The **Development** packages are primarily intended for testing and adventurous users.


| Distribution                                                                                          | Stable                                                                                                                     | Development                                                                            |
|-------------------------------------------------------------------------------------------------------|----------------------------------------------------------------------------------------------------------------------------|----------------------------------------------------------------------------------------|
| Ubuntu                                                                                                | [PPA Stable](https://launchpad.net/~christian-boxdoerfer/+archive/ubuntu/fsearch-stable)                                   | [PPA Daily](https://launchpad.net/~christian-boxdoerfer/+archive/ubuntu/fsearch-daily) |
| Arch Linux                                                                                            | [Official Repository](https://archlinux.org/packages/extra/x86_64/fsearch/)                                                                         | [AUR (git)](https://aur.archlinux.org/packages/fsearch-git/)                           |
| Fedora/RHEL/CentOS                                                                                    | [COPR Stable](https://copr.fedorainfracloud.org/coprs/cboxdoerfer/fsearch/)                                                | [COPR Nightly](https://copr.fedorainfracloud.org/coprs/cboxdoerfer/fsearch_nightly/)   |
| Debian                                                                                                | [OpenBuildService](https://software.opensuse.org//download.html?project=home%3Acboxdoerfer&package=fsearch#manualDebian)   |                                                                                        |
| openSUSE                                                                                              | [OpenBuildService](https://software.opensuse.org//download.html?project=home%3Acboxdoerfer&package=fsearch#manualopenSUSE) |                                                                                        |
| Flatpak ([limited features](https://github.com/cboxdoerfer/fsearch/wiki/Flatpak-version-limitations)) | [Flathub](https://flathub.org/apps/details/io.github.cboxdoerfer.FSearch)                                                  |                                                                                        |
| Solus*                                                                                             | [Solus Repository](https://dev.getsol.us/source/fsearch/)                                                                  |                                                                                        |
| FreeBSD*                                                                                           | [FreshPorts](https://www.freshports.org/sysutils/fsearch)                                                                  |                                                                                        |

(*) Not maintained by me

## Roadmap

<https://github.com/cboxdoerfer/fsearch/wiki/Roadmap>

## Build Instructions

<https://github.com/cboxdoerfer/fsearch/wiki/Build-instructions>

## Localization

The localization of FSearch is managed with Weblate.

<https://hosted.weblate.org/projects/fsearch/>

If you want to contribute translations please submit them there, instead of opening pull requests on GitHub. This also includes any suggestions to the English texts — English isn't my first language, so there are likely errors and unusual wordings.

Instructions can be found here:
<https://docs.weblate.org/en/latest/user/basic.html>

And of course: Thank you for taking the time to translate FSearch!

## Current Limitations

* Sorting lots of results by *Type* can be very slow, since gathering that information is expensive, and the data isn't
  indexed. This also means that when the view is sorted by *Type*, searching will reset the sort order to *Name*.

## Why yet another search utility?

Performance. On Windows I really like to use Everything Search Engine. It provides instant results as you type for all
your files and lots of useful features (regex, filters, bookmarks, ...). On Linux I couldn't find anything that's even
remotely as fast and powerful.

Before I started working on FSearch, I took a look at existing solutions. I tried MATE Search Tool (formerly GNOME
Search Tool), Recoll, Krusader (locate based search), SpaceFM File Search, Nautilus, ANGRYsearch and Catfish, to find
out whether it makes sense to improve those. However, they're not exactly what I was looking for:

- standalone application (not part of a file manager)
- written in a language with C like performance
- no dependencies to any specific desktop environment
- Qt5 or GTK3 based
- small memory usage (both hard drive and RAM)
- target audience: advanced users

## Looking for a command line interface?

I highly recommend [fzf](https://github.com/junegunn/fzf) or the obvious tools: find and (m)locate

## Why GTK3 and not Qt5?

I like both of them, and my long term goal is to provide console, GTK3 and Qt5 interfaces, or at least make it easy for
others to build those. However, for the time being it's only GTK3 because I like C more than C++, and I'm more familiar
with GTK development.

## Questions?

Email: christian.boxdoerfer[AT]posteo.de
