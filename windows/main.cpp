#include "pch.h"
#include "Crash.h"
#include "LaunchOptions.h"

int RunTray(MiDisplay::EngineLaunchOptions const& options);

int APIENTRY wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    Crash::Install();
    auto const options = MiDisplay::LaunchOptions::ParseCurrentProcessCommandLine();
    return RunTray(options);
}
