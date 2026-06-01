# Architecture Overview

## Application and UI layer

Responsible for launching the homebrew app, rendering the UI, handling input, showing authentication screens, and presenting playback information such as track title, artist, album, and album art.

Relevant areas:

- `source/main.c`
- `source/graphics.cpp`
- `source/hola/`
- `source/hola_scenes/`

## Session and networking layer

Responsible for session setup, authentication experiments, access-point resolution, metadata retrieval, protobuf messages, WebSocket-style communication, and remote device-state handling.

Relevant areas:

- `source/spotify/session.c`
- `source/spotify/login5.c`
- `source/spotify/handshake.c`
- `source/spotify/apresolve.c`
- `source/spotify/mercury.c`
- `source/spotify/dealer_ws.c`
- `source/spotify/connect_state.c`
- `source/spotify/proto/`

## Audio layer

Responsible for audio fetch/decode/playback experiments and integration with app state.

Relevant areas:

- `source/audioplay.c`
- `source/spotify/audiofetch.c`
- `source/spotify/audiokey.c`

## Shared utilities

Responsible for logging, conversion helpers, crypto/key-exchange helpers, and embedded third-party support libraries.

Relevant areas:

- `source/log.c`
- `include/log.h`
- `source/conv/`
- `source/dh/`
- `codelib/`
