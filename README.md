# xScal  

xScal enchances the game's Scaleform capabilities. 
 

## Network access

xScal connects to the internet for two things: the update check described
below, which can be turned off in `xscal.ini`, and a report when it finds a
plugin doing something disallowed (see [Disallowed plugins](#disallowed-plugins)). The report cannot be turned off.
xScal does not send telemetry or usage statistics,
does not download or run code, and does not read or change the game's own
network traffic.

### Address Library update check

**Purpose.** xScal needs a table of game addresses that matches the exact
Fallout 76 executable. Every game patch changes these addresses, and without a
matching table xScal stays inactive. The check fetches the table for a new
game build, or a corrected table for the current build, so users do not have to
wait for and install a manual download after each patch.

**When it connects.**

- At startup, when `Data\XSCAL\AddressLibrary\version-<game version>-<steam|gamepass>.bin`
  is missing or cannot be used (unsigned, damaged, or made for another build
  of the executable). This repeats on every launch until a usable file is
  installed.
- When a usable file is installed: at most once every 24 hours per game
  version, and on the first launch after xScal itself is updated.

**What it does.**

1. On a background thread, it sends one HTTPS GET request to
   `https://dcma.pl/addlib/v2/<file name>`, with 5-second timeouts. The file
   name contains only the game version and store, for example
   `version-1-7-27-11-steam.bin`. Nothing else is sent. As with any web
   request, the server sees the IP address and the requested file name.
2. It checks the response in memory before showing anything: a valid xScal
   signature, the game version, the store, the executable timestamp and image
   size, and the record format. A file that fails a check is discarded and the
   reason is written to the xScal log. The file holds only address and constant
   records; it cannot contain code.
3. It asks before installing. A Yes/No dialog names the game version and, for
   an update, the installed and new file revisions. A file is offered only when
   it is newer than the installed one.
   - **Yes** writes the file to `Data\XSCAL\AddressLibrary`. It is used after
     Fallout 76 is restarted.
   - **No** writes nothing. For an update, the declined file is recorded in a
     `.declined` file and is not offered again; a later, newer file is offered.
4. It records the time of the check in a `.checked` file next to the database.

If the server has no file or cannot be reached, xScal logs it and continues
with the installed file. When no usable file is installed, it shows an error
dialog with the Nexus link below.

**Turning it off.** Set `autoUpdate=false` in the `[AddressLibrary]` section.
xScal then makes no request. Install the files yourself from
https://www.nexusmods.com/fallout76/mods/4298/.

Code: `DownloadAddressLibrary` and `Library::Parse` in
[`src/address/address_library.cpp`](src/address/address_library.cpp),
`OfferAddressLibraryDownload` and `RunBackgroundJob` in
[`src/runtime/runtime.cpp`](src/runtime/runtime.cpp).

## Performance panel

`~` shows a panel with FPS, frame time, CPU use, RAM, VRAM and their graphs.
`Shift+~` lets the mouse point at parts of the bars to see their names and
sizes. While the panel is open the game gets no keyboard, mouse or controller
input; Alt+F4 still works. Esc closes the panel. With `Framegen.Pack2` installed, the panel also lists the Frame
Generation options: Up and Down select one, Left and Right change it.
The FPS OVERLAY row on the same tab turns on a thin one-line strip with FPS,
frame time, CPU, GPU load and time, VRAM and RAM that stays on screen while the
panel is closed. VRAM shows what the game uses and the most Windows or Proton
lets it use. GPU load comes from the NVIDIA driver; with other cards
only the GPU time is shown. TIMES IN OVERLAY adds a list
under it with the time per frame now, over the last 5 seconds and
at worst since the last loading screen, of the HUD (`HUDMenu.swf` with
its HUD mods), of the busiest other menu, of all plugins and of the five slowest
plugins by name, and writes these times to `xscal.log` once a minute.
The BA2 MODS tab lists the mod archives of `sResourceArchive2List` in load
order, then the ones turned off from the panel, then other `.ba2` files in
`Data` that no INI lists. Right turns the selected archive on and Left turns it off;
Shift+Up and Shift+Down move it in the load order. Right on the
last row, + ADD ARCHIVE, shows the `.ba2` files in `Data` that are not in the
list: select one and press Right to add it to the end of the load
order, turned on, or Left to go back. Delete takes the selected archive out of the list; it stays
out even when its file is in `Data`, until it is added again. Archives that are on are
numbered in load order, and names are shown as written in the INI. Each change is written to
`Fallout76Custom.ini` (`Project76Custom.ini` on Game Pass) at once (the first
change keeps a copy with `.xscal-backup` added to the name), and archives that are off keep their place
in `Data\XSCAL\Ba2Mods.ini`. The change is also applied to the running game:
an archive turned on is loaded, and the game's file index is rewritten so
later archives win again. Files the game has already loaded change only when
it loads them again, for example after a world change. An archive turned off
stays open until the game exits, and the game has at most 256 archive slots
for each archive type.
The HUD MODS tab lists the mods of `Data\hudmodloader.ini`. Right on the last
row, + ADD MOD, shows the `.swf` files in mod archives and `Data\Interface` that
are not in the list, with the archive each is in: Right adds the selected one,
Left goes back. Menu files of plugins are
shown too.
Settings are in the `[PerfPanel]` section of `xscal.ini`.

## Saving files

xScal saves a file by writing a temporary file and renaming it over the
original, so a failed save leaves the original intact. When the original is a
symbolic link, the file it points to is replaced and the link is kept.

Wine and Proton report a Unix symbolic link to a file as a regular file, and
the link is replaced there. Set `overwriteInPlace=true` in the `[Files]`
section of `xscal.ini` to write into the file itself instead. The link is
then kept, but a save that fails part-way leaves the file incomplete.

## Disallowed plugins

Plugins may not start programs, change other programs, or fake keyboard and
mouse input. xScal does not load such a plugin and tells you its name.

xScal may send a report to its developer when a plugin does something plugins may
not do. It holds the xScal and game versions, the plugin's name, ID, developer ID
and file hash, the reason and technical details about the plugin. It has no
account, character or PC name. For a plugin that was not loaded,
`plugin_report.txt` next to `xscal.log` shows the report.

## Source layout

- `src/address`: Address library loading
- `src/api`: AS3 callbacks, movie interface, mod storage and file commands
- `src/common`: Small shared helpers (JSON, ASCII case, log lines)
- `src/config`: Config, EXE profiles and updateable RVAs
- `src/datamanager`: Pip-Boy effect and time data providers
- `src/hook`: Vtable stuf MovieRoot routing, and other stuff... and things
- `src/input`: XInput hook, HID gamepad reader, input state and gamepad suppression
- `src/modules`: Built-in core and priority modules
- `src/platform`: Windows memory validation and diagnostics (i'm not even using windows)
- `src/plugins`: Plugin loading and signature checks
- `src/runtime`: Process initialization and shutdown, mostly.
- `src/scaleform`: Handler, values, and bridge attachment

## ASM??
Yes, this extenders implements runtime forwarder. 

## Build

Requirements (Windows x64 only):

- Visual Studio 2019 or newer (or Build Tools) with the C++ workload and a Windows 10/11 SDK
- CMake 3.20+ on `PATH`
- xScal plugin SDK headers (the directory containing `xscal/plugin_api.h`) — not included in this repo
- [yyjson](https://github.com/ibireme/yyjson) source (the directory containing `yyjson.c` and `yyjson.h`) — not included in this repo
- [libdeflate](https://github.com/ebiggers/libdeflate) 1.22 source (the directory containing `libdeflate.h` and `lib/`) — not included in this repo. xScal uses it to decompress `.ba2` archive entries.

On the first build, run these from an x64 Native Tools / Developer Command Prompt. Doing so tells CMake where the SDK, yyjson and libdeflate are:

```bat
cmake -S . -B build -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release ^
  -DXSCAL_SDK_INCLUDE_DIR=C:\path\to\xscal-sdk\include ^
  -DXSCAL_YYJSON_DIR=C:\path\to\yyjson\src ^
  -DXSCAL_LIBDEFLATE_DIR=C:\path\to\libdeflate
build.bat
```

For later builds, just run:

```bat
build.bat
```

`build.bat` locates Visual Studio via `vswhere` when not already in a developer prompt. The output is `build\dxgi.dll`, and it is also copied to `dist\dxgi.dll`. Delete the `build` folder to reset the configured paths.

### Linux (cross-compile)

The Windows DLL can be cross-compiled with clang-cl and the MSVC CRT and Windows SDK fetched by [xwin](https://github.com/Jake-Shadle/xwin).

Requirements:

- CMake 3.29+, Ninja, and clang, lld, and llvm (`clang-cl`, `lld-link`, `llvm-lib`, `llvm-ml`, `llvm-mt`, `llvm-rc`, `llvm-readobj`), and Python 3
  - Fedora: `sudo dnf install cmake ninja-build clang lld llvm python3`
- xwin (`cargo install xwin --locked`), only if there is no Windows SDK in `~/.xwin` yet
- The same xScal plugin SDK headers, yyjson source and libdeflate source as on Windows

Build:

```sh
XSCAL_SDK_INCLUDE_DIR=/path/to/xscal-sdk/include \
XSCAL_YYJSON_DIR=/path/to/yyjson/src \
XSCAL_LIBDEFLATE_DIR=/path/to/libdeflate \
./build.sh
```

The first run downloads the Windows SDK and CRT into `~/.xwin` (accepting Microsoft's license). Set `XWIN_ROOT` to use an existing xwin splat elsewhere. The output is `build/fedora-xwin/dxgi.dll`, and it is also copied to `dist/dxgi.dll`.

## Extending callbacks

ActionScript callbacks are defined in [`src/api/scaleform_callbacks.cpp`](src/api/scaleform_callbacks.cpp).  

# DISCLAIMER

```text
THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE, AND NONINFRINGEMENT.

IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
CLAIM, DAMAGES, OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
TORT, OR OTHERWISE, ARISING FROM, OUT OF, OR IN CONNECTION WITH THE
SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```
