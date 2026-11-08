#include "resolve_stub.h"

#include <cstring>

#include "rcps4_resolve.h" // kImports table for NID -> name
#include "stub_extra.h"

namespace rcps4::runtime {

namespace {

// --- exact-name routes (plain C / dialog / Np* / streaming) ---

struct Route {
    const char* name;
    void* func;
};

const Route kRoutes[] = {
    // sockets: fail closed (lobby net is dead offline)
    {"accept", (void*)&stub_offline_net},
    {"bind", (void*)&stub_offline_net},
    {"connect", (void*)&stub_offline_net},
    {"getsockname", (void*)&stub_offline_net},
    {"listen", (void*)&stub_offline_net},
    {"recv", (void*)&stub_offline_net},
    {"recvfrom", (void*)&stub_offline_net},
    {"send", (void*)&stub_offline_net},
    {"sendto", (void*)&stub_offline_net},
    {"setsockopt", (void*)&stub_offline_net},
    {"shutdown", (void*)&stub_offline_net},
    {"socket", (void*)&stub_no_socket},
    {"inet_ntop", (void*)&stub_null_ntop},
    {"inet_pton", (void*)&stub_zero_pton},
    // NpTus: creates/async/poll fail signed-out, deletes succeed
    {"sceNpTusCreateNpTitleCtx", (void*)&stub_signed_out},
    {"sceNpTusCreateRequest", (void*)&stub_signed_out},
    {"sceNpTusDeleteNpTitleCtx", (void*)&stub_zero},
    {"sceNpTusDeleteRequest", (void*)&stub_zero},
    {"sceNpTusGetFriendsVariableAsync", (void*)&stub_signed_out},
    {"sceNpTusPollAsync", (void*)&stub_signed_out},
    // NpManager / WebApi: signed-out
    {"sceNpGetUserIdByOnlineId", (void*)&stub_signed_out},
    {"sceNpHasSignedUp", (void*)&stub_zero}, // false
    {"sceNpWebApiCreateHandle", (void*)&stub_signed_out},
    {"sceNpWebApiCreateServicePushEventFilter", (void*)&stub_signed_out},
    {"sceNpWebApiRegisterServicePushEventCallback", (void*)&stub_signed_out},
    // NpToolkit: Parameters ctor & Interface::init to capture event callback
    {"_ZN3sce7Toolkit2NP10ParametersC1EPFvRKNS1_5EventEERNS1_9NpTitleIdEPvmPNS1_19AllocImplementationE", (void*)&rcps4_toolkit_parameters_ctor},
    {"_ZN3sce7Toolkit2NP10ParametersC2EPFvRKNS1_5EventEERNS1_9NpTitleIdEPvmPNS1_19AllocImplementationE", (void*)&rcps4_toolkit_parameters_ctor},
    {"_ZN3sce7Toolkit2NP9Interface4initERNS1_10ParametersEb", (void*)&rcps4_toolkit_init},
    // NpToolkit trophy hooks
    {"_ZN3sce7Toolkit2NP6Trophy9Interface17trophyRegisterSetEPKNS1_21RegisterTrophyRequestEb", (void*)&rcps4_toolkit_trophy_register_set},
    {"_ZN3sce7Toolkit2NP6Trophy9Interface12trophyUnlockEPKNS1_19UnlockTrophyRequestEb", (void*)&rcps4_toolkit_trophy_unlock},
    {"_ZN3sce7Toolkit2NP6Trophy9Interface18trophyRetrieveListEPKNS1_25RetrieveTrophyListRequestEPNS1_9Utilities6FutureINS1_10TrophyInfoEEEb", (void*)&stub_zero},
    {"_ZN3sce7Toolkit2NP6Trophy9Interface18trophyRetrieveGameEPKNS1_25RetrieveTrophyGameRequestEPNS1_9Utilities6FutureINS1_14TrophyGameInfoEEEb", (void*)&stub_zero},
    // dialogs: auto-finish
    {"sceErrorDialogClose", (void*)&stub_zero},    {"sceErrorDialogInitialize", (void*)&stub_zero},
    {"sceErrorDialogOpen", (void*)&stub_zero},
    {"sceErrorDialogTerminate", (void*)&stub_zero},
    {"sceErrorDialogUpdateStatus", (void*)&errdlg_update},
    {"sceSaveDataDialogGetResult", (void*)&savedlg_getresult},
    // streaming/recording: init-OK, do nothing
    {"sceGameLiveStreamingEnableLiveStreaming", (void*)&stub_zero},
    {"sceGameLiveStreamingInitialize", (void*)&stub_zero},
    {"sceGameLiveStreamingTerminate", (void*)&stub_zero},
    {"sceVideoRecordingSetInfo", (void*)&stub_zero},
};

// --- mangled C++ (NpToolkit lobby cards): classify by Itanium patterns ---
// ctors/dtors/construct/destroy -> void (never touch members);
// allocate -> NULL (loud, never silent corruption); deallocate -> free;
// service init/requests -> -1 (fail fast, never hang on a dead Future);
// idle queries/getters -> 0.

bool has(const char* hay, const char* needle) {
    return std::strstr(hay, needle) != nullptr;
}

void* classify_cpp(const char* mangled) {
    if (has(mangled, "8allocateE")) {
        return (void*)&stub_null;
    }
    if (has(mangled, "10deallocateE")) {
        return (void*)&stub_free;
    }
    if (has(mangled, "C1E") || has(mangled, "C2E") || has(mangled, "D0Ev") ||
        has(mangled, "D1Ev") || has(mangled, "D2Ev") ||
        has(mangled, "9constructE") || has(mangled, "7destroyE")) {
        return (void*)&stub_void;
    }
    if (has(mangled, "4initE") || has(mangled, "11sendMessageE") ||
        has(mangled, "11getGameData") || has(mangled, "11getItemList") ||
        has(mangled, "17setMessageUseFlag") || has(mangled, "12getVariables") ||
        has(mangled, "12setVariables") ||
        has(mangled, "14getFriendslist") || has(mangled, "10getNetInfo") ||
        has(mangled, "15terminateService")) {
        return (void*)&stub_minus_one;
    }
    return (void*)&stub_zero;
}

const char* name_of(const char* nid) {
    const ImportEntry* e = find_import(nid);
    return e ? e->name : nullptr;
}

} // namespace

void* resolve_stub(const char* nid) {
    const char* name = name_of(nid);
    if (!name) {
        return nullptr;
    }
    for (const auto& r : kRoutes) {
        if (std::strcmp(r.name, name) == 0) {
            return r.func;
        }
    }
    if (name[0] == '_' && name[1] == 'Z') {
        return classify_cpp(name); // mangled toolkit symbols
    }
    return nullptr;
}

} // namespace rcps4::runtime
