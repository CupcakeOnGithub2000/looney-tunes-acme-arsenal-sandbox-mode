#pragma once

namespace acme
{
    void InstallCrashHandlers();   // process-wide, call once from main
    void InstallThreadAltStack();  // call at the start of every host thread
}
