#pragma once

// GStreamer output descriptions passed to UxPlay. The runtime self-test parses
// them, so a typo or an unsupported property fails the build.

// By default, sound that is queued while the audio device opens, or during a
// network hiccup, is never caught up and stays late for the whole session. Drop
// the oldest sound beyond about 90 ms instead, and use a 40 ms device buffer.
// wasapisink is used because wasapi2sink always keeps a 500 ms buffer.
inline constexpr char kLowLatencyAudioSink[] =
    "queue leaky=downstream max-size-buffers=8 max-size-bytes=0 max-size-time=0"
    " ! wasapisink buffer-time=40000 latency-time=10000";

// UxPlay's own -fs option leaves no way back to a window, so set both options.
inline constexpr char kFullscreenD3D12Sink[] =
    "d3d12videosink fullscreen-on-alt-enter=true fullscreen=true";
