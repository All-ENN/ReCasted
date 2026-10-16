#pragma once

// Env-gated GPU call tracing (RC_TRACE_GPU=1): wrappers log name + key args +
// return value, then delegate to the real bbgpu implementation resolved by NID.
// Permanent infrastructure, default off. Integer/pointer args travel in 64-bit
// regs on SysV, so uint64_t placeholders forward them exactly.

namespace rcps4::runtime {

// Returns a tracing wrapper for a GPU func name, or nullptr.
void* trace_wrap(const char* func);

} // namespace rcps4::runtime
