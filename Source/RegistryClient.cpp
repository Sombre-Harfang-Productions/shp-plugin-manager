#include "RegistryClient.h"

namespace
{
constexpr const char* kUserAgent = "SHPPluginManager/0.1";

juce::String stripVersionPrefix (juce::String tag)
{
    if (tag.startsWithIgnoreCase ("v"))
        tag = tag.substring (1);
    return tag.trim();
}

juce::String expandPattern (const juce::String& pattern, const juce::String& version)
{
    return pattern.replace ("{version}", version);
}

constexpr const char* kLibraryUser = "shp";

// Index paths come from the server: refuse anything that could escape the library folder.
bool isSafeRelativePath (const juce::String& p)
{
    if (p.isEmpty() || p.startsWithChar ('/') || p.containsChar ('\\') || p.containsChar (':'))
        return false;

    for (auto& seg : juce::StringArray::fromTokens (p, "/", ""))
        if (seg.isEmpty() || seg == "." || seg == "..")
            return false;

    return true;
}
}

juce::String RegistryClient::libraryAuthHeader (const juce::String& password)
{
    const auto creds = juce::String (kLibraryUser) + ":" + password;
    return "Authorization: Basic " + juce::Base64::toBase64 (creds) + "\r\n";
}

RegistryClient::RegistryClient() = default;
RegistryClient::~RegistryClient() = default;

void RegistryClient::fetch (FetchCallback callback)
{
    auto manifestUrlCopy = manifestUrl;
    auto tokenCopy = githubToken;
    auto passwordCopy = libraryPassword;

    pool.addJob ([manifestUrlCopy, tokenCopy, passwordCopy, cb = std::move (callback)]() mutable
    {
        auto result = fetchBlocking (manifestUrlCopy, tokenCopy, passwordCopy);

        juce::MessageManager::callAsync ([cb = std::move (cb), result = std::move (result)]() mutable
        {
            cb (std::move (result));
        });
    });
}

RegistryFetchResult RegistryClient::fetchBlocking (juce::String manifestUrl,
                                                   juce::String githubToken,
                                                   juce::String libraryPassword)
{
    RegistryFetchResult result;

    juce::URL url (manifestUrl);
    url = url.withParameter ("_cb", juce::String (juce::Time::currentTimeMillis()));

    juce::String fetchError;
    const auto manifestJson = httpGet (url, githubToken, fetchError);

    auto logFile = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
                       .getChildFile ("SHP").getChildFile ("manager").getChildFile ("debug.log");
    logFile.getParentDirectory().createDirectory();
    logFile.replaceWithText ("URL: " + url.toString(true) + "\nError: " + fetchError + "\nJSON:\n" + manifestJson);

    if (manifestJson.isEmpty())
    {
        result.manifestError = fetchError.isNotEmpty() ? fetchError
                                                       : "Empty manifest response";
        return result;
    }

    juce::String parseError;
    if (! parseManifest (manifestJson, result.plugins, parseError))
    {
        result.manifestError = parseError;
        return result;
    }

    result.manifestOk = true;

    for (auto& plugin : result.plugins)
    {
        if (plugin.isLibrary)
            resolveLibraryIndex (plugin, libraryPassword);
        else
            resolveLatestRelease (plugin, githubToken);
    }

    return result;
}

juce::String RegistryClient::httpGet (const juce::URL& url,
                                      const juce::String& githubToken,
                                      juce::String& outError)
{
    juce::String headers;
    headers << "User-Agent: " << kUserAgent << "\r\n";
    headers << "Accept: application/vnd.github+json\r\n";
    if (githubToken.isNotEmpty())
        headers << "Authorization: Bearer " << githubToken << "\r\n";

    return httpGetWithHeaders (url, headers, outError);
}

juce::String RegistryClient::httpGetWithHeaders (const juce::URL& url,
                                                 const juce::String& headers,
                                                 juce::String& outError)
{
    int statusCode = 0;
    juce::StringPairArray responseHeaders;

    auto options = juce::URL::InputStreamOptions (juce::URL::ParameterHandling::inAddress)
        .withExtraHeaders (headers)
        .withConnectionTimeoutMs (15000)
        .withStatusCode (&statusCode)
        .withResponseHeaders (&responseHeaders);

    auto stream = url.createInputStream (options);

    if (stream == nullptr)
    {
        outError = "Network error: could not open " + url.toString (false);
        return {};
    }

    if (statusCode >= 400)
    {
        outError = "HTTP " + juce::String (statusCode) + " for " + url.toString (false);
        return {};
    }

    return stream->readEntireStreamAsString();
}

bool RegistryClient::parseManifest (const juce::String& json,
                                    std::vector<RegistryPlugin>& outPlugins,
                                    juce::String& outError)
{
    auto root = juce::JSON::parse (json);
    if (! root.isObject())
    {
        outError = "Manifest root is not a JSON object";
        return false;
    }

    auto* plugins = root.getProperty ("plugins", {}).getArray();
    if (plugins == nullptr)
    {
        outError = "Manifest missing 'plugins' array";
        return false;
    }

    outPlugins.clear();
    outPlugins.reserve ((size_t) plugins->size());

    for (auto& v : *plugins)
    {
        RegistryPlugin p;
        p.id             = v.getProperty ("id", {}).toString();
        p.slug           = v.getProperty ("slug", {}).toString();
        p.name           = v.getProperty ("name", {}).toString();
        p.category       = v.getProperty ("category", {}).toString();
        p.githubRepo     = v.getProperty ("github_repo", {}).toString();
        p.tagPrefix      = v.getProperty ("tag_prefix", {}).toString();
        p.assetPattern   = v.getProperty ("asset_pattern", {}).toString();
        p.vst3BundleName = v.getProperty ("vst3_bundle_name", {}).toString();
        p.description    = v.getProperty ("description", {}).toString();
        p.iconUrl        = v.getProperty ("icon_url", {}).toString();

        if (p.id.isNotEmpty() && p.githubRepo.isNotEmpty())
            outPlugins.push_back (std::move (p));
    }

    // Optional (added after schema v2 shipped; older managers simply ignore it).
    if (auto* libraries = root.getProperty ("libraries", {}).getArray())
    {
        for (auto& v : *libraries)
        {
            RegistryPlugin p;
            p.isLibrary   = true;
            p.id          = v.getProperty ("id", {}).toString();
            p.slug        = v.getProperty ("slug", {}).toString();
            p.name        = v.getProperty ("name", {}).toString();
            p.category    = v.getProperty ("category", "sample-library").toString();
            p.indexUrl    = v.getProperty ("index_url", {}).toString();
            p.folderName  = v.getProperty ("folder_name", {}).toString().trim();
            p.description = v.getProperty ("description", {}).toString();
            p.iconUrl     = v.getProperty ("icon_url", {}).toString();

            if (p.folderName.isEmpty())
                p.folderName = p.name;

            // folder_name becomes a directory under the libraries path: one plain segment only.
            const bool folderOk = isSafeRelativePath (p.folderName) && ! p.folderName.containsChar ('/');

            if (p.id.isNotEmpty() && p.indexUrl.startsWithIgnoreCase ("https://") && folderOk)
                outPlugins.push_back (std::move (p));
        }
    }

    // Optional, like "libraries": Claude Code skills packages (older managers ignore it).
    if (auto* skills = root.getProperty ("skills", {}).getArray())
    {
        for (auto& v : *skills)
        {
            RegistryPlugin p;
            p.isClaudeSkills = true;
            p.id           = v.getProperty ("id", {}).toString();
            p.slug         = v.getProperty ("slug", {}).toString();
            p.name         = v.getProperty ("name", {}).toString();
            p.category     = v.getProperty ("category", "claude-skills").toString();
            p.githubRepo   = v.getProperty ("github_repo", {}).toString();
            p.tagPrefix    = v.getProperty ("tag_prefix", {}).toString();
            p.assetPattern = v.getProperty ("asset_pattern", {}).toString();
            p.description  = v.getProperty ("description", {}).toString();
            p.iconUrl      = v.getProperty ("icon_url", {}).toString();
            p.installDir   = v.getProperty ("install_dir", {}).toString().trim();

            // install_dir must be an absolute folder, not a drive root, without "..".
            if (p.installDir.isNotEmpty()
                && (! juce::File::isAbsolutePath (p.installDir)
                    || p.installDir.contains ("..")
                    || juce::File (p.installDir).getParentDirectory() == juce::File (p.installDir)))
                p.installDir = {};

            // slug names the package folder under %APPDATA%\SHP\manager\packages.
            const bool slugOk = p.slug.isNotEmpty()
                             && p.slug.containsOnly ("abcdefghijklmnopqrstuvwxyz0123456789-_");

            if (p.id.isNotEmpty() && p.githubRepo.isNotEmpty() && p.assetPattern.isNotEmpty() && slugOk)
                outPlugins.push_back (std::move (p));
        }
    }

    return true;
}

void RegistryClient::resolveLibraryIndex (RegistryPlugin& library,
                                          const juce::String& libraryPassword)
{
    if (libraryPassword.isEmpty())
    {
        library.releaseError = "Enter the library password in Settings";
        return;
    }

    juce::String headers;
    headers << "User-Agent: " << kUserAgent << "\r\n";
    headers << "Accept: application/json\r\n";
    headers << libraryAuthHeader (libraryPassword);

    juce::String err;
    const auto json = httpGetWithHeaders (juce::URL (library.indexUrl), headers, err);
    if (json.isEmpty())
    {
        library.releaseError = err.contains ("HTTP 401") ? "Wrong library password (check Settings)"
                             : err.contains ("HTTP 404") ? "Library not published yet"
                             : (err.isNotEmpty() ? err : "Empty library index");
        return;
    }

    auto root = juce::JSON::parse (json);
    auto* files = root.getProperty ("files", {}).getArray();
    const auto version = root.getProperty ("version", {}).toString().trim();
    if (! root.isObject() || files == nullptr || version.isEmpty())
    {
        library.releaseError = "Invalid library index";
        return;
    }

    for (auto& f : *files)
    {
        LibraryFile lf;
        lf.path   = f.getProperty ("path", {}).toString();
        lf.size   = (juce::int64) f.getProperty ("size", 0);
        lf.sha256 = f.getProperty ("sha256", {}).toString().toLowerCase();

        if (! isSafeRelativePath (lf.path) || lf.sha256.length() != 64 || lf.size < 0)
        {
            library.releaseError = "Invalid entry in library index: " + lf.path;
            library.libraryFiles.clear();
            return;
        }

        library.libraryTotalSize += lf.size;
        library.libraryFiles.push_back (std::move (lf));
    }

    library.latestVersion = version;

    ChangelogEntry entry;
    entry.version = version;
    entry.date    = root.getProperty ("generated_at", {}).toString().substring (0, 10);
    entry.body    = root.getProperty ("notes", {}).toString().trim();
    if (entry.body.isNotEmpty())
        library.changelog.push_back (std::move (entry));
}

void RegistryClient::resolveLatestRelease (RegistryPlugin& plugin,
                                           const juce::String& githubToken)
{
    // Branch 1 — namespaced multi-plugin repo (e.g. shp-builds): list releases and
    // pick the first one whose tag starts with our prefix. Collect all for changelog.
    if (plugin.tagPrefix.isNotEmpty())
    {
        const auto listUrl = "https://api.github.com/repos/" + plugin.githubRepo
                           + "/releases?per_page=100";

        juce::String err;
        const auto json = httpGet (juce::URL (listUrl), githubToken, err);
        if (json.isEmpty())
        {
            plugin.releaseError = err.isNotEmpty() ? err : "No release available";
            return;
        }

        auto root = juce::JSON::parse (json);
        auto* arr = root.getArray();
        if (arr == nullptr)
        {
            plugin.releaseError = "Invalid releases JSON";
            return;
        }

        // /releases is ordered by created_at desc, so the first match is the latest.
        // Iterate ALL matching releases to build the full changelog.
        for (auto& rel : *arr)
        {
            const auto tag = rel.getProperty ("tag_name", {}).toString();
            if (! tag.startsWith (plugin.tagPrefix))
                continue;

            const auto ver = tag.substring (plugin.tagPrefix.length()).trim();

            // First match → resolve asset download URL
            if (plugin.latestVersion.isEmpty())
            {
                plugin.latestVersion = ver;
                const auto expected = expandPattern (plugin.assetPattern, ver);

                if (auto* assets = rel.getProperty ("assets", {}).getArray())
                {
                    for (auto& a : *assets)
                    {
                        const auto name = a.getProperty ("name", {}).toString();
                        if (name.equalsIgnoreCase (expected))
                        {
                            plugin.latestAssetUrl = a.getProperty ("browser_download_url", {}).toString();
                            break;
                        }
                    }
                }

                if (plugin.latestAssetUrl.isEmpty())
                    plugin.releaseError = "No asset matching " + expected;
            }

            // Collect changelog entry for every matching release
            ChangelogEntry entry;
            entry.version = ver;
            entry.date    = rel.getProperty ("published_at", {}).toString().substring (0, 10);
            entry.body    = rel.getProperty ("body", {}).toString().trim();
            plugin.changelog.push_back (std::move (entry));
        }

        if (plugin.latestVersion.isEmpty())
            plugin.releaseError = "No release found with prefix " + plugin.tagPrefix;

        return;
    }

    // Branch 2 — legacy single-plugin repo: use /releases/latest.
    const auto apiUrl = "https://api.github.com/repos/" + plugin.githubRepo + "/releases/latest";

    juce::String err;
    const auto body = httpGet (juce::URL (apiUrl), githubToken, err);

    if (body.isEmpty())
    {
        plugin.releaseError = err.isNotEmpty() ? err : "No release available";
        return;
    }

    auto root = juce::JSON::parse (body);
    if (! root.isObject())
    {
        plugin.releaseError = "Invalid release JSON";
        return;
    }

    const auto tag = root.getProperty ("tag_name", {}).toString();
    plugin.latestVersion = stripVersionPrefix (tag);
    if (plugin.latestVersion.isEmpty())
    {
        plugin.releaseError = "Release has no tag_name";
        return;
    }

    const auto expected = expandPattern (plugin.assetPattern, plugin.latestVersion);

    if (auto* assets = root.getProperty ("assets", {}).getArray())
    {
        for (auto& a : *assets)
        {
            const auto name = a.getProperty ("name", {}).toString();
            if (name.equalsIgnoreCase (expected))
            {
                plugin.latestAssetUrl = a.getProperty ("browser_download_url", {}).toString();
                break;
            }
        }
    }

    if (plugin.latestAssetUrl.isEmpty())
        plugin.releaseError = "No asset matching " + expected;

    // Single changelog entry from /releases/latest
    ChangelogEntry entry;
    entry.version = plugin.latestVersion;
    entry.date    = root.getProperty ("published_at", {}).toString().substring (0, 10);
    entry.body    = root.getProperty ("body", {}).toString().trim();
    plugin.changelog.push_back (std::move (entry));
}
