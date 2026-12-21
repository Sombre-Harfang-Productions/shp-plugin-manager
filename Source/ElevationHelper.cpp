#include "ElevationHelper.h"
#include <string>

#if JUCE_WINDOWS
 #include <windows.h>
 #include <shellapi.h>
#endif

namespace ElevationHelper
{

bool isProcessElevated()
{
   #if JUCE_WINDOWS
    HANDLE token = nullptr;
    if (! OpenProcessToken (GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;

    TOKEN_ELEVATION elevation {};
    DWORD size = sizeof (elevation);
    const bool ok = GetTokenInformation (token, TokenElevation, &elevation, sizeof (elevation), &size) != 0;
    CloseHandle (token);
    return ok && elevation.TokenIsElevated != 0;
   #else
    return false;
   #endif
}

int runHelperCopy (const juce::File& sourceBundle, const juce::File& destinationBundle)
{
    if (! sourceBundle.isDirectory())
    {
        juce::Logger::writeToLog ("Helper: source missing: " + sourceBundle.getFullPathName());
        return 2;
    }

    if (destinationBundle.exists())
    {
        if (! destinationBundle.deleteRecursively())
        {
            juce::Logger::writeToLog ("Helper: failed to delete existing destination: "
                                      + destinationBundle.getFullPathName());
            return 3;
        }
    }

    destinationBundle.getParentDirectory().createDirectory();

    auto result = sourceBundle.copyDirectoryTo (destinationBundle);
    return result ? 0 : 4;
}

bool runElevatedCopy (const juce::File& sourceBundle,
                      const juce::File& destinationBundle,
                      juce::String& outError)
{
   #if JUCE_WINDOWS
    const auto exePath = juce::File::getSpecialLocation (juce::File::currentExecutableFile).getFullPathName();

    auto quote = [] (const juce::String& s) -> juce::String
    {
        return "\"" + s + "\"";
    };

    juce::String params;
    params << "--install-helper "
           << quote (sourceBundle.getFullPathName()) << " "
           << quote (destinationBundle.getFullPathName());

    const std::wstring exeW (exePath.toWideCharPointer());
    const std::wstring paramsW (params.toWideCharPointer());

    SHELLEXECUTEINFOW sei {};
    sei.cbSize       = sizeof (sei);
    sei.fMask        = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NO_CONSOLE;
    sei.lpVerb       = L"runas";
    sei.lpFile       = exeW.c_str();
    sei.lpParameters = paramsW.c_str();
    sei.nShow        = SW_HIDE;

    if (! ShellExecuteExW (&sei))
    {
        const DWORD err = GetLastError();
        if (err == ERROR_CANCELLED)
            outError = "UAC elevation prompt was cancelled.";
        else
            outError = "ShellExecuteExW failed (Windows error " + juce::String ((int) err) + ").";
        return false;
    }

    if (sei.hProcess == nullptr)
    {
        outError = "Elevated helper process handle was not returned.";
        return false;
    }

    WaitForSingleObject (sei.hProcess, INFINITE);

    DWORD exitCode = 1;
    GetExitCodeProcess (sei.hProcess, &exitCode);
    CloseHandle (sei.hProcess);

    if (exitCode == 0)
        return true;

    switch (exitCode)
    {
        case 2:  outError = "Helper error (2): extracted bundle missing."; break;
        case 3:  outError = "Helper error (3): could not remove existing bundle (DAW may still have it loaded): "
                            + destinationBundle.getFullPathName(); break;
        case 4:  outError = "Helper error (4): failed to copy bundle to "
                            + destinationBundle.getFullPathName(); break;
        case 10: outError = "Helper error (10): invalid helper arguments."; break;
        default: outError = "Helper exited with code " + juce::String ((int) exitCode) + "."; break;
    }
    return false;
   #else
    juce::ignoreUnused (sourceBundle, destinationBundle);
    outError = "Elevated install is only supported on Windows.";
    return false;
   #endif
}

} // namespace ElevationHelper
