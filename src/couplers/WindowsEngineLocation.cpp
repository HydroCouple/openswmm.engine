// SPDX-License-Identifier: Apache-2.0
/**
 * @file WindowsEngineLocation.cpp
 * @brief Lets an installed component find the engine DLL (MSVC only).
 *
 * Windows has no run path. A component is installed in lib/hydrocouple/components and the engine
 * DLL in bin, and LoadLibrary searches neither folder for a dependency of the library it loads.
 * A host that has not loaded the engine itself could therefore not load an installed component.
 * So the component delay-loads the engine (/DELAYLOAD in CMakeLists.txt), the hook below says
 * where the engine is, and DllMain binds the engine while the component loads. A component whose
 * engine cannot be found then fails to load, as a library with an ordinary dependency does.
 */
#include <windows.h>
#include <delayimp.h>
#include <filesystem>
#include <string.h>
#include <string>

namespace {
FARPROC WINAPI locateEngine(unsigned notification, PDelayLoadInfo info) {
    if (notification != dliNotePreLoadLibrary || _stricmp(info->szDll, OPENSWMM_ENGINE_DLL) != 0)
        return nullptr;
    // The engine of a host that runs one (SWMMVis, the command line program) is the one to use.
    // Loading the installed file by its path as well would put two engines in the process.
    HMODULE engine = nullptr;
    if (GetModuleHandleExA(0, info->szDll, &engine))
        return reinterpret_cast<FARPROC>(engine);
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&locateEngine), &self))
        return nullptr;
    std::wstring file(32768, L'\0');
    file.resize(GetModuleFileNameW(self, file.data(), DWORD(file.size())));
    const auto folder = std::filesystem::path(file).parent_path();
    // Beside the component, then where the engine is installed relative to the components.
    for (const auto& candidate : {folder / OPENSWMM_ENGINE_DLL,
                                  folder / OPENSWMM_ENGINE_FROM_COMPONENTS / OPENSWMM_ENGINE_DLL}) {
        // With the altered search path the engine's own dependencies are looked for beside it.
        engine = LoadLibraryExW(candidate.lexically_normal().c_str(), nullptr,
                                LOAD_WITH_ALTERED_SEARCH_PATH);
        if (engine)
            return reinterpret_cast<FARPROC>(engine);
    }
    return nullptr; // The usual search follows: the program's folder, the system, PATH.
}
} // namespace

extern "C" const PfnDliHook __pfnDliNotifyHook2 = locateEngine;

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    return reason != DLL_PROCESS_ATTACH ||
           SUCCEEDED(__HrLoadAllImportsForDll(OPENSWMM_ENGINE_DLL));
}
