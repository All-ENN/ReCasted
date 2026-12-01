#include "rc_prepare.h"
#include <iostream>

#ifdef RCPREPARE_NO_PSEUDO_RELOC
// Built with -static and -Wl,--disable-runtime-pseudo-reloc: the linker verifies
// zero runtime pseudo-relocations exist, omitting MinGW's VirtualProtect/VirtualQuery CRT stub.
extern "C" void _pei386_runtime_relocator(void) {}
#endif

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "Usage:\n  " << argv[0] << " <game-dir> [out-dir]\n";
        return 1;
    }

    std::filesystem::path game_dir = argv[1];
    std::filesystem::path out_dir = (argc >= 3) ? argv[2] : ".";

    std::string error_msg;
    bool ok = rc::PrepareGame(game_dir, out_dir, &error_msg, [](const std::string& line) {
        std::cout << line << std::endl;
    });

    if (!ok) {
        std::cerr << "[ERROR] " << error_msg << std::endl;
        return 1;
    }

    return 0;
}
