# IRPFFmpeg

[Russian version](README_RU.md) · [Quick start](#quick-start) · [Screenshots](#screenshots)

IRPFFmpeg is a Windows desktop **internet radio player** focused on **faithful sound reproduction**. Tune in to stations from an M3U playlist, see track information and artwork, and record broadcasts to MP3 or FLAC. You can also play local MP3, FLAC, WAV, M4A, AAC, Ogg and Opus files from your music folders.

FFmpeg decodes audio for playback without re-encoding it. The player processes the signal in 32-bit floating point and outputs it through WASAPI. The final limiter protects against digital clipping on peaks, while optional GainRider reduces the level when the limiter is working too hard. LUFS normalization and a six-band parametric EQ are available when you need more consistent loudness or precise tonal adjustments.

The project is a lightweight C++17 Win32 application: no Electron, no browser shell, with a separate launcher that prepares the FFmpeg/SDL2 DLL environment.

[Watch a short IRPFFmpeg demo on YouTube](https://youtu.be/X2e2nDBxn6Y).

![IRPFFmpeg normal mode](docs/assets/normal_mode.png)

Normal mode with a radio station playing: the live spectrum is below the cover, with the station list and playback controls on the right.

## Local music

The **Folders** tab lets you browse music folders and subfolders, then play the files in the selected folder in order. The waveform below the list lets you seek to any point in a local track. For MP3 and FLAC files, you can preview an image and add or replace the front cover without re-encoding the audio. The optional **Local track pre-gain** setting measures loudness in the background and applies the adjustment when the track starts. Ready adjustments are saved between sessions and reused for unchanged files.

![Local track playing with waveform seeking and PG shown in the status bar](docs/assets/local-folders.png)

## Screenshots

Normal mode with the Windows dark theme:

![IRPFFmpeg normal mode in the Windows dark theme](docs/assets/normal_dark_mode.png)

Compact mode with and without the spectrum:

![IRPFFmpeg compact mode with spectrum](docs/assets/compact_mode.png)

![IRPFFmpeg compact mode without spectrum](docs/assets/compact_mode_without_spektr.png)

## Features

- play internet radio streams by URL;
- browse and edit multiple M3U station playlists without interrupting playback;
- play local music from folders and subfolders, with waveform seeking and automatic playback of the next track;
- preview, add or replace front cover artwork in MP3 and FLAC files;
- add, delete, rename, save and switch stations from the interface;
- show ICY/stream metadata and technical stream status;
- keep user-defined station names unchanged when stream metadata is updated;
- handle problematic streams with corrupted or unstable audio more robustly;
- search, download and cache cover art;
- record the current broadcast to `Rec`;
- export recordings to MP3 320 kbit/sec or FLAC;
- write metadata and cover art to recordings when available;
- adjust volume with the volume dial and tune a six-band parametric equalizer with a live frequency-response graph;
- Stereo Width, Exciter, DeepBass, Speech Intelligibility Compressor, Station LUFS Normalizer, GainRider and final limiter;
- minimize to the system tray;
- compact mode with spectrum visualization, elapsed playback time, current track text, previous-station button and restore-to-normal button;
- optional always-on-top behavior for the compact window;
- optional spectrum-free compact mode that keeps only the current-track bar and controls;
- persistent compact-window position across mode changes and application restarts;
- show a cover/title popup on track change while the app is in the tray or compact mode;
- choose the interface language: Russian or English;
- launch through `Start_IRPFFmpeg.exe`, which checks runtime DLLs and starts the main app.

## Quick Start

1. Download [the archive with the required libraries](https://github.com/AsSergjo/IRPFFmpeg/releases/download/v1.0.3/IRPFFmpeg-support-win-x64.zip) unless you already have the `heap_dll` folder.
2. From [GitHub Releases](https://github.com/AsSergjo/IRPFFmpeg/releases), download `IRPFFmpeg-v2.2.0.0-project-win-x64.zip`. Extract both archives into the same folder.
3. Run `Start_IRPFFmpeg.exe`. Launching `IRPFFmpeg.exe` directly bypasses the launcher that sets up the DLL search path.

For an update, close the player and extract only the project archive over the existing installation. Keep your `app.dat` and `playlist.m3u`: back them up first and skip replacing them. Reuse the existing `heap_dll`.

### How to use

1. **Listen to radio.** Open **Stations**, click `playlist.m3u`, then double-click a station. To connect another `.m3u`, go back to the playlist catalog and click **+**. To add one URL, right-click the station list inside a playlist and select **Add station**.
2. **Play music from your disk.** Open **Folders**, click **+**, choose a music folder and double-click it to open it. Double-click a track to play it, or select it and click the waveform below the list to start at that point. During local playback, the waveform seeks within the current track. The next file in that folder starts automatically when the track ends.
3. **Add or replace artwork in a local track.** Right-click an MP3 or FLAC and select **Add or replace artwork…**. Preview the image and click **Embed in file**. If the track is playing, playback resumes from the same point after saving.
4. **Adjust audio or record.** Use the volume dial and the equalizer button below the lists on the right. To record a radio stream, choose MP3 or FLAC in **Settings**, then click the round record button. Click it again to stop; files are saved in `Rec`.
5. **Switch to compact mode.** Double-click the cover. For a single-line window, enable **Compact mode without spectrum** in **Settings**. Double-click the track line or click the restore button to return to the normal window.

**Local track pre-gain** is enabled by default on new installations and can be turned off in **Settings**. When the measurement is ready at track start, the adjustment is shown as `PG` in the status bar.

On restart the player restores the last tab and selected station or local file without starting playback.

Open **History** to see previous radio tracks. Change the interface language in **Settings → Language**. For more detail, see the [user guide (Russian)](docs/USER_GUIDE.md).

### Runtime files

`IRPFFmpeg-support-win-x64.zip` contains only third-party runtime DLLs inside `heap_dll` and is not tied to the application version. It only needs to change when the third-party DLL set changes.

Versioned project archives contain the two EXEs, language files, documentation, a starter playlist and default settings. They do not include third-party DLLs or screenshots. The screenshot gallery is available in the [online README](https://github.com/AsSergjo/IRPFFmpeg#screenshots).

Minimal working folder layout after extracting the DLL support archive and the project archive:

```text
Start_IRPFFmpeg.exe
IRPFFmpeg.exe
heap_dll/
  avcodec-62.dll
  avfilter-11.dll
  avformat-62.dll
  avutil-60.dll
  jpeg62.dll
  libpng16.dll
  SDL2.dll
  SDL2_image.dll
  swresample-6.dll
  swscale-9.dll
  turbojpeg.dll
  zlib1.dll
Language/
  english.lng
  russian.lng
LICENSE
THIRD_PARTY_NOTICES.md
```

If you assemble the package manually, use x64 DLLs only and do not mix files from different builds.

Where to get DLLs manually:

- FFmpeg DLLs (`avcodec`, `avfilter`, `avformat`, `avutil`, `swresample`, `swscale`) - from the official FFmpeg download page: https://ffmpeg.org/download.html. FFmpeg publishes source code and links to Windows builds such as gyan.dev and BtbN. You need a shared/dev x64 build and DLLs from its `bin` folder.
- `SDL2.dll` - from official SDL2 Visual C++ archives: https://www.libsdl.org/release/. Usually this is an archive like `SDL2-devel-...-VC.zip`; the DLL is inside `lib\x64`.
- `SDL2_image.dll` - from SDL2_image releases: https://github.com/libsdl-org/SDL_image/releases. Use a Windows x64/VC package compatible with your SDL2 version.
- `libpng16.dll`, `jpeg62.dll`, `turbojpeg.dll`, `zlib1.dll` - image/compression libraries. They are usually included with SDL2_image/your dependency bundle or can be obtained through vcpkg (`x64-windows`). For releases, use the exact DLLs that were built and tested with the app.

If the launcher reports missing DLLs, restore the missing files to `heap_dll` or download the full release archive again.

During runtime, the application may create:

```text
app.dat         - settings and state
Rec/            - recorded tracks
cover_cache/    - cover cache
debug_log.txt   - diagnostic log, if logging is enabled
```

When a stream sends invalid audio data, the app skips those frames, temporarily shows `Skipping corrupted data from server...` and keeps waiting for a stable audio profile without noisy FFmpeg messages in the status line.

## Building From Source

Requirements:

- Windows 10/11;
- Visual Studio 2022;
- MSVC toolset v143;
- Windows SDK 10;
- C++17;
- FFmpeg development package with `include`, `lib` and `bin`;
- SDL2 and SDL2_image.

Open `IRPFFmpeg.sln` in Visual Studio and build `Release|x64`.

The current project paths are configured in `IRPFFmpeg.vcxproj`:

```text
D:\Code\ffmpeg-dev\include
D:\Code\ffmpeg-dev\lib
D:\Code\ffmpeg-dev\bin
C:\dev\vcpkg\installed\x64-windows\include\SDL2
C:\dev\vcpkg\installed\x64-windows\lib
```

If your dependencies are in a different location, update the project properties or `.vcxproj`.

Detailed build instructions: [docs/BUILD.md](docs/BUILD.md).

## Project Structure

```text
IRPFFmpeg.sln              - Visual Studio solution
IRPFFmpeg.vcxproj          - main application
Start_IRPFFmpeg.vcxproj    - launcher application
IRPFFmpeg.cpp/.h           - Win32 UI, state management, playback
audio_dsp.cpp/.h           - audio processing
file_recording.cpp/.h      - MP3/FLAC recording and metadata
cover_art.cpp/.h           - cover search, download and caching
metadata_decode.cpp/.h     - text metadata decoding
language_manager.cpp/.h    - interface localization
compact_mode.cpp/.h        - compact window mode
util.cpp/.h                - shared utilities
Language/                  - interface localization files
docs/                      - user and developer documentation
```

Architecture details: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Documentation

- [User guide](docs/USER_GUIDE.md)
- [Build instructions](docs/BUILD.md)
- [Release preparation](docs/RELEASE.md)
- [Architecture](docs/ARCHITECTURE.md)
- [GitHub repository description](docs/GITHUB_REPOSITORY.md)
- [Contributing](CONTRIBUTING.md)
- [Changelog](CHANGELOG.md)
- [Third-party notices](THIRD_PARTY_NOTICES.md)
- [Authors](AUTHORS.md)

## GitHub Publishing

The repository is prepared as source code. Build outputs, `x64/`, `.vs/`, temporary settings, cover cache and recordings are excluded through `.gitignore`.

Ready EXE/DLL packages should be published through GitHub Releases, not stored in git history. See [docs/RELEASE.md](docs/RELEASE.md).

## License

IRPFFmpeg source code is distributed under the MIT License. See [LICENSE](LICENSE).

MIT License allows using, modifying and distributing the code, but requires preserving the copyright notice and license text in copies or substantial portions of the software.

If you use IRPFFmpeg code in another project, attribution is appreciated where practical:

```text
Uses code from IRPFFmpeg by AsSergjo: https://github.com/AsSergjo
```

This attribution request is not an additional restriction beyond the MIT License.

Third-party components are distributed under their own terms:

- FFmpeg DLLs - LGPL/GPL according to the exact FFmpeg build;
- SDL2 and SDL2_image - zlib license;
- other runtime libraries - according to their own licenses.

Details and release requirements: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
