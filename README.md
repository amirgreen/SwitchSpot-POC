# SwitchSpot

SwitchSpot is an unofficial experimental Nintendo Switch homebrew client prototype.

The codebase explores systems-level implementation topics in a constrained homebrew runtime, including networking, session management, metadata retrieval, album-art rendering, audio pipeline experiments, protobuf messages, and remote playback-state handling.

> **Status:** experimental source snapshot. This is not an official integration, not a production client, and not intended for end-user distribution.

## Features

- Nintendo Switch homebrew application structure and UI rendering.
- Session setup and authentication-flow experiments.
- Metadata and album-art retrieval.
- Audio fetch/decode/playback pipeline experiments.
- WebSocket-style communication handling.
- Protobuf-based message handling.
- Remote device-state publication and command-handling experiments.
- Local runtime logging for playback and state synchronization debugging.

## Limitations

- Playback transfer and remote-control behavior are experimental.
- Queue, shuffle, seek, and device synchronization behavior may be incomplete or unstable.
- Generated binaries, logs, credentials, local authentication state, and packet captures are not part of the repository.
- The repository is provided as an experimental source snapshot.

## Build prerequisites

Install the Switch portlibs needed by the project in a devkitPro environment:

```bash
sudo dkp-pacman -S switch-sdl2 switch-sdl2_ttf switch-sdl2_image switch-libogg switch-libvorbis
```

Build:

```bash
make
```

Generated Switch homebrew outputs are ignored by Git.

## Repository contents

Important areas of the source tree:

- `source/spotify/` — networking, session, metadata, protobuf, and playback-state experiments.
- `source/spotify/proto/` — protocol message definitions and generated C bindings.
- `source/hola/` and `source/hola_scenes/` — UI and scene logic.
- `source/audioplay.c` — audio playback integration.
- `include/` — shared headers.
- `docs/` — architecture and repository notes.

## Disclaimer

This project is unofficial and is not affiliated with, endorsed by, sponsored by, or approved by Spotify, Nintendo, or any related company or platform owner.

It should not be presented as an official Spotify client, official Spotify Connect implementation, or finished consumer product. Do not publish credentials, tokens, account data, runtime logs, packet captures, generated binaries, or stable account/device identifiers.

## Third-party code and licenses

This project uses or references the following libraries/projects:

- [cJSON](https://github.com/DaveGamble/cJSON), licensed under MIT.
- [protobuf-c](https://github.com/protobuf-c/protobuf-c), licensed under BSD-2.0.
- [gmp-mini](https://gmplib.org/), licensed under GPL-2.0 or newer.
- [shannon](https://web.archive.org/web/20080719073929/http://www.qualcomm.com.au/PublicationsDocs/Shannon-1.0.tgz), licensed under Apache-1.1.
- [libogg](https://github.com/xiph/ogg), licensed under BSD-2.0.
- [libvorbis](https://github.com/xiph/vorbis), licensed under BSD-2.0.
- [SDL2](https://github.com/libsdl-org/SDL) and the devkitPro Switch SDL fork, licensed under zLib.
- [SDL_ttf](https://github.com/libsdl-org/SDL_ttf), licensed under zLib.
- [FreeType](https://freetype.org/), licensed under the FreeType License.
- [SDL2_gfx](https://www.ferzkopp.net/wordpress/2016/01/02/sdl_gfx-sdl2_gfx/), licensed under zLib.
- [Inter](https://rsms.me/inter/), licensed under the SIL Open Font License 1.1.
- Protocol files and implementation ideas are based in part on the open-source [librespot](https://github.com/librespot-org/librespot) project, licensed under MIT.

See individual source folders and dependency files for additional license details.

## Acknowledgements

This project builds on the original 90spot homebrew codebase and extends it with experimental session, playback-state, and Spotify Connect-like behavior.
