#pragma once

#include <JuceHeader.h>
#include "RegistryClient.h"

class Settings;
class VersionTracker;

struct InstallRequest
{
    RegistryPlugin plugin;       // contains latestVersion, latestAssetUrl, vst3BundleName, id, name
};

struct InstallProgress
{
    enum class Stage
    {
        queued,
        verifying,          // libraries: checking which local files are up to date
        downloading,
        extracting,
        copying,
        done,
        failed
    };

    juce::String pluginId;
    Stage        stage      { Stage::queued };
    double       fraction   { 0.0 };          // 0..1, only meaningful in downloading
    juce::String message;                     // human-readable status
    juce::String errorDetail;                 // populated when Stage::failed
};

class InstallManager
{
public:
    using ProgressCallback = std::function<void (InstallProgress)>;

    InstallManager (Settings& settings, VersionTracker& tracker);
    ~InstallManager();

    void install   (RegistryPlugin plugin, ProgressCallback onProgress);
    void uninstall (const juce::String& pluginId,
                    const juce::String& vst3BundleName,
                    ProgressCallback onProgress);

    // Removes the skill folders a skills package installed (every agent), and its package files.
    void uninstallSkills (RegistryPlugin plugin, ProgressCallback onProgress);

    // Where Claude Code reads user skills: %CLAUDE_CONFIG_DIR%\skills, else ~/.claude/skills.
    static juce::File getClaudeSkillsDir();

    // Cross-tool user skills folder ~/.agents/skills, read by Antigravity (app and CLI) and Gemini CLI.
    static juce::File getSharedAgentSkillsDir();

    // Every agent skills folder a skills package is installed into (Claude Code, then the shared one).
    static juce::Array<juce::File> getAgentSkillsDirs();

    // Folder that receives the package content: the manifest's install_dir, else a
    // copy under %APPDATA%\SHP\manager\packages\<slug> (layout of manager 0.2.2).
    static juce::File getPackageDir (const RegistryPlugin& plugin);
    static juce::File getLegacyPackageDir (const juce::String& slug);

private:
    void runInstallJob (RegistryPlugin plugin, ProgressCallback onProgress);
    void runLibraryInstallJob (RegistryPlugin library, ProgressCallback onProgress);

    // Installs a skills package from its extracted archive. Returns an empty string on
    // success, else an error message (detail in outDetail).
    juce::String installClaudeSkills (const RegistryPlugin& plugin,
                                      const juce::File& extractDir,
                                      juce::String& outDetail);

    static juce::Array<juce::File> findSkillDirs (const juce::File& dir);

    // Downloads url into `part`, resuming from its current size when the server allows it.
    static bool downloadResumable (const juce::URL& url,
                                   const juce::File& part,
                                   juce::int64 expectedSize,
                                   const juce::String& authHeader,
                                   std::function<void (juce::int64)> onBytes,
                                   juce::String& outError);

    static juce::File downloadAsset (const juce::URL& assetUrl,
                                     const juce::File& targetFile,
                                     const juce::String& githubToken,
                                     std::function<void (double)> onFraction,
                                     juce::String& outError);

    static juce::File findSingleVst3Bundle (const juce::File& dir);

    void post (ProgressCallback& cb, InstallProgress p);

    Settings&       settings;
    VersionTracker& tracker;
    juce::ThreadPool pool { 1 };
};
