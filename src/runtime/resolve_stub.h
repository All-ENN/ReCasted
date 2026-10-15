#pragma once

// STUB tier: offline-console behavior — fail closed (sockets, Np*),
// auto-OK (dialogs), do-nothing init (LiveStreaming, VideoRecording),
// never-completing futures (NpToolkit lobby cards).

namespace rcps4::runtime {

void* resolve_stub(const char* nid);

} // namespace rcps4::runtime
