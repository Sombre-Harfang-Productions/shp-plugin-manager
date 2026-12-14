#pragma once

#include <JuceHeader.h>
#include "PluginInfo.h"

// One file of a sample library, as listed in the server's index.json.
struct LibraryFile
{
    juce::String path;              // relative, '/'-separated (e.g. "Samples/Mic A/C3.flac")
    juce::int64  size { 0 };
    juce::String sha256;            // lowercase hex
};

struct RegistryPlugin
{
    juce::String id;
    juce::String slug;
    juce::String name;
    juce::String category;
    juce::String githubRepo;        // "owner/repo" — may be shared across plugins (e.g. shp-builds)
    juce::String tagPrefix;         // e.g. "vocalstrip-v"; empty = use /releases/latest
    juce::String assetPattern;      // e.g. "shp-vocalstrip-{version}-win64.zip"
    juce::String vst3BundleName;    // e.g. "SHP Vocal Strip.vst3"
    juce::String description;
    juce::String iconUrl;
    juce::String manualUrl;

    // Resolved from GitHub Releases API
    juce::String latestVersion;     // tag without prefix; empty if no release
    juce::String latestAssetUrl;    // direct download URL of the matched .zip; empty if none
    juce::String releaseError;      // human-readable error message (e.g. rate limit, no release)

    std::vector<ChangelogEntry> changelog;  // all versions, latest first

    // Sample libraries (DecentSampler) — listed under "libraries" in the manifest and
    // served file-by-file from the SHP libraries server instead of GitHub Releases.
    bool         isLibrary { false };
    juce::String indexUrl;          // https://shp-libraries.gabtech.ca/<slug>/index.json
    juce::String folderName;        // folder created inside the libraries directory
    std::vector<LibraryFile> libraryFiles;  // resolved from index.json
    juce::int64  libraryTotalSize { 0 };

    // Agent skills packages (Claude Code, Gemini) — listed under "skills" in the manifest. Released on
    // GitHub like plugins, but the zip holds skill folders (each with a SKILL.md) that
    // are installed into ~/.claude/skills and ~/.agents/skills instead of the VST3 directory.
    bool         isClaudeSkills { false };
    juce::String installDir;        // "install_dir": common folder for the package content
                                    // (e.g. C:\SHP\AIMixingAssistant); empty = %APPDATA% package copy
};

struct RegistryFetchResult
{
    bool manifestOk { false };
    juce::String manifestError;     // if manifestOk is false
    std::vector<RegistryPlugin> plugins;
};

class RegistryClient
{
public:
    using FetchCallback = std::function<void (RegistryFetchResult)>;

    RegistryClient();
    ~RegistryClient();

    // Starts an async fetch. Callback runs on the JUCE message thread.
    void fetch (FetchCallback callback);

    void setManifestUrl (juce::String url) { manifestUrl = std::move (url); }
    void setGithubToken (juce::String token) { githubToken = std::move (token); }
    void setLibraryPassword (juce::String pw) { libraryPassword = std::move (pw); }

    // "Authorization: Basic …\r\n" header line for the libraries server.
    static juce::String libraryAuthHeader (const juce::String& password);

private:
    static RegistryFetchResult fetchBlocking (juce::String manifestUrl,
                                              juce::String githubToken,
                                              juce::String libraryPassword);

    static juce::String httpGet (const juce::URL& url,
                                 const juce::String& githubToken,
                                 juce::String& outError);

    static juce::String httpGetWithHeaders (const juce::URL& url,
                                            const juce::String& headers,
                                            juce::String& outError);

    static void resolveLibraryIndex (RegistryPlugin& library,
                                     const juce::String& libraryPassword);

    static bool parseManifest (const juce::String& json,
                               std::vector<RegistryPlugin>& outPlugins,
                               juce::String& outError);

    static void resolveLatestRelease (RegistryPlugin& plugin,
                                      const juce::String& githubToken);

    juce::String manifestUrl
        { "https://raw.githubusercontent.com/Sombre-Harfang-Productions/shp-plugin-registry/main/manifest.json" };
    juce::String githubToken;
    juce::String libraryPassword;

    juce::ThreadPool pool { 1 };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (RegistryClient)
};
