// The guard against a path that is too long for the graphics driver. See rl_exe_path.h.
//
// It runs before wWinMain, as the first of the program's initialisers: main.cpp's Create
// would be too late, because SDL has asked Windows for the graphics adapters by then
// (windowed_app_main_sdl.cpp: app_context.Initialize()). So nothing here may use anything
// of the rest of the program that has to be set up first.
//
// Nothing of Direct3D is loaded by then either: CMakeLists.txt has d3d12.dll and dxgi.dll loaded
// at their first use, where Windows would else load them with the program, before any code of it.
//
// Never test it with a real path of that length: that is the crash it is there for.
// RL_TEST_EXE_PATH_BYTES=<n> makes it believe that the path is n bytes long, if that is
// more than it is.
// RL_TEST_MODULES_AT_GUARD=1 prints on stderr which DLLs are loaded when the guard runs.

#include "rl_exe_path.h"

#include <ports_menu_files/self_update.h>  // BoxesOff: it only reads the environment

#include <string>

namespace rl_exe_path {

static_assert(Utf8Bytes(L"") == 0);
static_assert(Utf8Bytes(L"C:\\Games\\rally.exe") == 18);
static_assert(Utf8Bytes(L"\u00e9") == 2);
static_assert(Utf8Bytes(L"\u30b2\u30fc\u30e0") == 9);
static_assert(!TooLong(259) && TooLong(260));

}  // namespace rl_exe_path

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace rl_exe_path {
namespace {

// This port's own.
constexpr const char* kGame = "SEGA Rally Online Arcade";
constexpr const wchar_t* kGameWide = L"SEGA Rally Online Arcade";
constexpr const char* kExample = "C:\\Games\\Rally";

void PrintModules() {
  HMODULE modules[512];
  DWORD bytes = 0;
  if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) return;
  if (bytes > sizeof(modules)) bytes = sizeof(modules);
  for (DWORD i = 0; i < bytes / sizeof(HMODULE); ++i) {
    char name[MAX_PATH] = "";
    K32GetModuleBaseNameA(GetCurrentProcess(), modules[i], name, MAX_PATH);
    std::fprintf(stderr, "at the guard: %s\n", name);
  }
  std::fflush(stderr);
}

int Check() {
  if (const char* print = std::getenv("RL_TEST_MODULES_AT_GUARD"); print != nullptr && *print == '1') PrintModules();
  std::wstring path(32768, L'\0');   // the longest Windows has
  path.resize(GetModuleFileNameW(nullptr, path.data(), DWORD(path.size())));
  std::size_t bytes = Utf8Bytes(path);
  if (const char* test = std::getenv("RL_TEST_EXE_PATH_BYTES"); test != nullptr && *test != '\0') {
    // The larger of the two: the variable can make the guard speak, never keep it quiet. (No number reads as 0.)
    bytes = std::max<std::size_t>(bytes, std::strtoull(test, nullptr, 10));
  }
  if (!TooLong(bytes)) return 0;
  const std::string text =
      std::string(kGame) + " did not start: the name of the folder it is in is too long.\n\nWith all the folders above "
      "it, it takes " + std::to_string(bytes) + " bytes, and " + std::to_string(kLimit) +
      " or more can crash the graphics driver, and the whole PC with it. (A Japanese, Chinese or Korean letter takes "
      "three bytes.)\n\nMove the game to a folder with a short name, such as " + kExample + ", and start it again.";
  std::string flat = text;
  for (char& c : flat) {
    if (c == '\n') c = ' ';
  }
  std::fprintf(stderr, "error: %s\n", flat.c_str());
  std::fflush(stderr);
  if (!pmenu::update::BoxesOff()) {
    MessageBoxW(nullptr, std::wstring(text.begin(), text.end()).c_str(), kGameWide,   // (the text is ASCII)
                MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
  }
  std::_Exit(kTooLong);
}

// Before every initialiser of the program's own (they are in the "user" group, this is in "lib").
#pragma init_seg(lib)
const int g_checked = Check();

}  // namespace
}  // namespace rl_exe_path
#endif
