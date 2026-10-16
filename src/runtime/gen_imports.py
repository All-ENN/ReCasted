#!/usr/bin/env python3
"""Generate import_table.inc from nid_table.txt + verdict rules.

Inputs (both local-only, gitignored):
  nid_table.txt              committed here: `NID lib-module prx func` per import
                             (derived once from the game eboot + ShadPS4 aerolib.inl;
                              see README.md)
  ../../external/bloodborne_pc/src/import_names.inc
                             symbol names the bbport runtime already implements

A Ratchet function name present in import_names.inc is COPY (the bbport
resolver matches by symbol name, so adding the NID spelling is enough).
Everything else gets a verdict by provider module, mirroring
docs/STATIC_ASSETS_SPEC_PLAN.md §8.6.
"""
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
BB_INC = HERE / "../../external/bloodborne_pc/src/import_names.inc"

# Provider modules whose imports are offline-console stubs (fail closed /
# auto-OK / never-complete futures). Applied only to names bbport lacks.
STUB_PRX = {
    "libSceNpToolkit.prx", "libSceNet.prx", "libSceNpTus.prx",
    "libSceNpManager.prx", "libSceNpWebApi.prx", "libSceNpCommon.prx",
    "libSceNpCommerce.prx", "libSceNpMatching2.prx", "libSceNpScoreRanking.prx",
    "libSceNpSns.prx", "libSceNpSnsFacebookDialog.prx", "libSceNpAuth.prx",
    "libSceErrorDialog.prx", "libSceSaveDataDialog.prx", "libSceCommonDialog.prx",
    "libSceGameCustomDataDialog.prx", "libSceInvitationDialog.prx",
    "libSceGameLiveStreaming.prx", "libSceVideoRecording.prx",
    "libSceHttp.prx", "libSceSsl.prx", "libSceNetCtl.prx",
}

ADAPT_PRX = set()  # emptied 2026-10-16: all 50 Gnm/VideoOut names turned out
# registered in bbport's vendored shadPS4 (multiline LIB_FUNCTIONs) with identical
# NIDs (NID = f(name)), so bbgpu_resolve() takes Ratchet keys AS-IS. Kept as a
# tier for genuinely new GPU entry points, should any appear.
RESEARCH_PRX = {"libScePlayGo.prx"}  # real chunk-streaming semantics first

# Known but deliberately unimplemented: the loader trap names the caller.
# Fios FH helpers need the opaque FH truth; unwind/segment-info are debug-only.
# (sceAjmBatchJobRunSplitBufferRa, sceAudioOutOutputs, sceSaveDataInitialize3
# and sceSaveDataMount2 used to be here; they are SYMBOL_FORWARD now.)
PENDING_NAMES = {
    "sceFiosDeallocatePassthruFH", "sceFiosFHToFileno", "sceFiosFilenoToFH",
    "sceKernelGetModuleInfoForUnwind", "sceKernelInternalMemoryGetModuleSegmentInfo",
    "gmtime_s",
}

# Implemented by bbport under plain symbol names, but Bloodborne never imports
# them, so no Bloodborne NID spelling exists to forward. Resolved by symbol
# through the stock dispatcher (runtime_symbol() is spelling-agnostic); see
# resolve_copy.cpp (symbol_forward). Verdict Copy, bodies are stock.
SYMBOL_FORWARD = {
    "sceAjmBatchJobRunSplitBufferRa", "sceAudioOutOutputs",
    "sceSaveDataInitialize3", "sceSaveDataMount2",
}

# Covered by bbport but routed to OUR wrappers anyway: thread creation must not
# return before the child attached its TCB (bbport fills GuestThread.tcb
# asynchronously in host_start; Ratchet's pool-create reads handle[0]
# synchronously and treats NULL as failure -> render-init SEGV). See
# resolve_copy.cpp (create_await_attach).
COPY_OVERRIDE = {
    "scePthreadCreate", "pthread_create", "pthread_create_name_np",
    # DebugRaiseExceptionOnReleaseMode is a no-op on retail PS4 (Sony libc's
    # abort()/catchReturnFromMain path); bbport's shared raise_exception STOPS.
    # The plain (non-release) variant keeps stopping: real asserts stay loud.
    "sceKernelDebugRaiseExceptionOnReleaseMode",
}


def registry_nids():
    """NIDs registered in bbport's vendored shadPS4 libs (multiline-safe)."""
    import glob
    found = set()
    base = HERE / "../../external/bloodborne_pc/gpu/shadps4/core/libraries"
    for path in glob.glob(str(base / "*" / "*.cpp")):
        txt = re.sub(r"\s+", " ", Path(path).read_text(errors="replace"))
        for m in re.finditer(r'LIB_FUNCTION\("([^"]+)"', txt):
            found.add(m.group(1))
    return found

# libkernel/libScePosix socket calls: fail closed offline.
SOCKET_NAMES = {
    "accept", "bind", "connect", "listen", "recv", "recvfrom", "recvmsg",
    "send", "sendto", "sendmsg", "socket", "setsockopt", "getsockopt",
    "getsockname", "getpeername", "shutdown", "socketclose", "sceNetSocketClose",
    "sceNetRecv", "sceNetInetPton", "sceNetSetsockopt",
    "inet_ntop", "inet_pton", "getaddrinfo", "freeaddrinfo",
}


def covered_names():
    names = set()
    for line in BB_INC.read_text(errors="replace").splitlines():
        m = re.findall(r'"([^"]+)"', line)
        if len(m) >= 2:
            names.add(m[1])
    return names


def main():
    covered = covered_names()
    registry = registry_nids()
    entries = []
    seen = set()
    for line in (HERE / "nid_table.txt").read_text().splitlines():
        parts = line.split()
        if len(parts) < 4:
            continue
        nid, _mod, prx, func = parts[0], parts[1], parts[2], parts[3]
        assert nid not in seen, f"duplicate NID {nid}"
        seen.add(nid)
        if func in PENDING_NAMES:
            verdict = "Pending"
        elif func in COPY_OVERRIDE or func in SYMBOL_FORWARD:
            verdict = "Copy"  # our wrapper / stock-by-symbol (see above)
        elif func in covered or nid.split("#")[0] in registry:
            verdict = "Forward"  # stock bbport runtime / bbgpu, zero changes
        elif prx in STUB_PRX or func in SOCKET_NAMES:
            verdict = "Stub"
        elif prx in ADAPT_PRX:
            verdict = "Adapt"
        elif prx in RESEARCH_PRX:
            verdict = "Research"
        else:
            verdict = "Copy"  # host libc / trivial variant of a covered API
        entries.append((nid, prx, func, verdict))
    assert len(entries) >= 574, f"expected 574+ imports, got {len(entries)}"
    with open(HERE / "import_table.inc", "w") as f:
        f.write("// GENERATED by gen_imports.py — do not hand-edit.\n")
        for nid, prx, func, verdict in entries:
            f.write(f'{{"{nid}", "{prx}", "{func}", '
                    f"Verdict::{verdict}}},\n")
    from collections import Counter
    print("entries:", len(entries), Counter(v for _, _, _, v in entries))


if __name__ == "__main__":
    sys.exit(main())
