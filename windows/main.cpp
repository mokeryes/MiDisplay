#include "pch.h"
#include "Crash.h"

int RunTray();

int APIENTRY wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    Crash::Install();
    return RunTray();
}
