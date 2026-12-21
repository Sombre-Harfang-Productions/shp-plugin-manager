#include "InstallManager.h"
#include "Settings.h"
#include "VersionTracker.h"
#include "ElevationHelper.h"
#include <set>

namespace
{
constexpr const char* kUserAgent = "SHPPluginManager/0.1";

juce::File tempWorkDir()
{
    return juce::File::getSpecialLocation (juce::File::tempDirectory)
        .getChildFile ("shp-manager");
}

juce::String sanitize (juce::String s)
{
    return s.retainCharacters ("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.");
}

// ── Sample-library helpers ─────────────────────────────────────────────────
// Each installed library folder holds a hidden record of what the manager put there
// (path → sha256), so updates only fetch changed files and only delete files the
// manager itself installed.
constexpr const char* kLibraryStateFile = ".shp-library.json";

bool shouldAbort()
{
    auto* job = juce::ThreadPoolJob::getCurrentThreadPoolJob();
    return job != nullptr && job->shouldExit();
}

juce::File libraryFileFor (const juce::File& root, const juce::String& relPath)
{
    return root.getChildFile (relPath.replace ("/", juce::File::getSeparatorString()));
}

juce::String encodeUrlPath (const juce::String& relPath)
{
    juce::StringArray segs;
    for (auto& seg : juce::StringArray::fromTokens (relPath, "/", ""))
        segs.add (juce::URL::addEscapeChars (seg, true));
    return segs.joinIntoString ("/");
}

juce::String sha256Of (const juce::File& f)
{
    return juce::SHA256 (f).toHexString().toLowerCase();
}

std::map<juce::String, juce::String> loadLibraryState (const juce::File& stateFile)
{
    std::map<juce::String, juce::String> out;
    if (! stateFile.existsAsFile())
        return out;

    auto root = juce::JSON::parse (stateFile);
    if (auto* arr = root.getProperty ("files", {}).getArray())
        for (auto& v : *arr)
        {
            const auto path = v.getProperty ("path", {}).toString();
            if (path.isNotEmpty())
                out[path] = v.getProperty ("sha256", {}).toString();
        }
    return out;
}

bool saveLibraryState (const juce::File& stateFile,
                       const std::map<juce::String, juce::String>& files)
{
    juce::Array<juce::var> arr;
    for (auto& [path, sha] : files)
    {
        juce::DynamicObject::Ptr o = new juce::DynamicObject();
        o->setProperty ("path",   path);
        o->setProperty ("sha256", sha);
        arr.add (juce::var (o.get()));
    }

    juce::DynamicObject::Ptr root = new juce::DynamicObject();
    root->setProperty ("schema", 1);
    root->setProperty ("files",  std::move (arr));
    return stateFile.replaceWithText (juce::JSON::toString (juce::var (root.get()), false));
}

juce::String formatBytes (juce::int64 b)
{
    if (b >= (juce::int64) 1000 * 1000 * 1000) return juce::String ((double) b / 1.0e9, 2) + " GB";
    if (b >= (juce::int64) 1000 * 1000)        return juce::String ((double) b / 1.0e6, 1) + " MB";
    return juce::String ((double) b / 1.0e3, 0) + " KB";
}
}

InstallManager::InstallManager (Settings& s, VersionTracker& t)
    : settings (s), tracker (t)
{
}

InstallManager::~InstallManager() = default;

void InstallManager::post (ProgressCallback& cb, InstallProgress p)
{
    if (! cb)
        return;
    juce::MessageManager::callAsync ([cb, p = std::move (p)]() mutable { cb (std::move (p)); });
}

void InstallManager::install (RegistryPlugin plugin, ProgressCallback onProgress)
{
    pool.addJob ([this, plugin = std::move (plugin), onProgress = std::move (onProgress)]() mutable
    {
        if (plugin.isLibrary)
            runLibraryInstallJob (std::move (plugin), std::move (onProgress));
        else
            runInstallJob (std::move (plugin), std::move (onProgress));
    });
}

void InstallManager::uninstall (const juce::String& pluginId,
                                const juce::String& vst3BundleName,
                                ProgressCallback onProgress)
{
    pool.addJob ([this, pluginId, vst3BundleName, onProgress = std::move (onProgress)]() mutable
    {
        InstallProgress p; p.pluginId = pluginId; p.stage = InstallProgress::Stage::copying;
        p.message = "Removing bundle…";
        post (onProgress, p);

        bool ok = true;

        if (auto entry = tracker.get (pluginId))
        {
            juce::File bundle (entry->installPath);
            if (bundle.isDirectory())
                ok = bundle.deleteRecursively();
        }
        else if (vst3BundleName.isNotEmpty())   // never resolve to the VST3 folder itself
        {
            // fallback: derive path from current settings + bundle name
            auto bundle = settings.getInstallPath().getChildFile (vst3BundleName);
            if (bundle.isDirectory())
                ok = bundle.deleteRecursively();
        }

        tracker.recordUninstall (pluginId);

        InstallProgress done; done.pluginId = pluginId;
        done.stage = ok ? InstallProgress::Stage::done : InstallProgress::Stage::failed;
        done.message = ok ? "Uninstalled." : "Could not delete bundle.";
        if (! ok) done.errorDetail = done.message;
        post (onProgress, done);
    });
}

void InstallManager::runInstallJob (RegistryPlugin plugin, ProgressCallback onProgress)
{
    auto postStage = [&] (InstallProgress::Stage s, juce::String msg, double frac = 0.0)
    {
        InstallProgress p;
        p.pluginId = plugin.id;
        p.stage    = s;
        p.message  = std::move (msg);
        p.fraction = frac;
        post (onProgress, p);
    };

    auto fail = [&] (juce::String message, juce::String detail = {})
    {
        InstallProgress p;
        p.pluginId    = plugin.id;
        p.stage       = InstallProgress::Stage::failed;
        p.message     = std::move (message);
        p.errorDetail = std::move (detail);
        post (onProgress, p);
    };

    if (plugin.latestAssetUrl.isEmpty())
    {
        fail ("No downloadable asset for this release.");
        return;
    }

    const auto workDir = tempWorkDir().getChildFile (sanitize (plugin.slug + "-" + plugin.latestVersion));
    workDir.deleteRecursively();
    workDir.createDirectory();

    const auto zipFile = workDir.getChildFile (sanitize (plugin.slug + "-" + plugin.latestVersion + ".zip"));
    const auto extractDir = workDir.getChildFile ("extracted");

    // ── 1. Download ─────────────────────────────────────────────────────────
    postStage (InstallProgress::Stage::downloading, "Downloading…", 0.0);

    juce::String dlError;
    auto downloaded = downloadAsset (juce::URL (plugin.latestAssetUrl),
                                     zipFile,
                                     settings.getGithubToken(),
                                     [&] (double f)
                                     {
                                         InstallProgress p;
                                         p.pluginId = plugin.id;
                                         p.stage    = InstallProgress::Stage::downloading;
                                         p.fraction = f;
                                         p.message  = "Downloading… " + juce::String (juce::roundToInt (f * 100.0)) + "%";
                                         post (onProgress, p);
                                     },
                                     dlError);

    if (! downloaded.existsAsFile())
    {
        fail ("Download failed.", dlError);
        return;
    }

    // ── 2. Extract ──────────────────────────────────────────────────────────
    postStage (InstallProgress::Stage::extracting, "Extracting…");

    extractDir.createDirectory();
    juce::ZipFile zf (downloaded);
    auto extractResult = zf.uncompressTo (extractDir, true);
    if (extractResult.failed())
    {
        fail ("Extraction failed.", extractResult.getErrorMessage());
        return;
    }

    if (plugin.isClaudeSkills)
    {
        postStage (InstallProgress::Stage::copying, "Installing skills…");

        juce::String detail;
        const auto error = installClaudeSkills (plugin, extractDir, detail);
        if (error.isNotEmpty())
        {
            fail (error, detail);
            return;
        }

        workDir.deleteRecursively();

        InstallProgress done;
        done.pluginId = plugin.id;
        done.stage    = InstallProgress::Stage::done;
        done.message  = "Installed v" + plugin.latestVersion + " (restart your AI agent)";
        post (onProgress, done);
        return;
    }

    auto extractedBundle = findSingleVst3Bundle (extractDir);
    if (! extractedBundle.isDirectory())
    {
        fail ("Bundle not found in archive.",
              "No single .vst3 folder at the top level of "
                  + downloaded.getFileName());
        return;
    }

    if (! extractedBundle.getFileName().equalsIgnoreCase (plugin.vst3BundleName))
    {
        // not fatal — registry's vst3_bundle_name vs actual archive name mismatch.
        juce::Logger::writeToLog ("Note: archive bundle '" + extractedBundle.getFileName()
            + "' differs from manifest '" + plugin.vst3BundleName + "'. Using archive name.");
    }

    // ── 3. Copy / install ───────────────────────────────────────────────────
    postStage (InstallProgress::Stage::copying, "Installing…");

    const auto destBundle = settings.getInstallPath().getChildFile (plugin.vst3BundleName);

    bool installed = false;
    if (settings.installPathRequiresElevation() && ! ElevationHelper::isProcessElevated())
    {
        juce::String elevError;
        installed = ElevationHelper::runElevatedCopy (extractedBundle, destBundle, elevError);
        if (! installed)
        {
            fail ("Elevated install failed.", elevError);
            return;
        }
    }
    else
    {
        if (destBundle.exists())
        {
            if (! destBundle.deleteRecursively())
            {
                fail ("Could not remove existing bundle.",
                      "DAW may still have it loaded: " + destBundle.getFullPathName());
                return;
            }
        }
        destBundle.getParentDirectory().createDirectory();
        installed = extractedBundle.copyDirectoryTo (destBundle);
        if (! installed)
        {
            fail ("Copy failed.", "Target: " + destBundle.getFullPathName());
            return;
        }
    }

    tracker.recordInstall (plugin.id, plugin.latestVersion, destBundle);

    workDir.deleteRecursively();

    InstallProgress done;
    done.pluginId = plugin.id;
    done.stage    = InstallProgress::Stage::done;
    done.message  = "Installed v" + plugin.latestVersion;
    post (onProgress, done);
}

juce::File InstallManager::downloadAsset (const juce::URL& assetUrl,
                                          const juce::File& targetFile,
                                          const juce::String& githubToken,
                                          std::function<void (double)> onFraction,
                                          juce::String& outError)
{
    juce::String headers;
    headers << "User-Agent: " << kUserAgent << "\r\n";
    headers << "Accept: application/octet-stream\r\n";
    if (githubToken.isNotEmpty())
        headers << "Authorization: Bearer " << githubToken << "\r\n";

    int statusCode = 0;
    juce::StringPairArray responseHeaders;

    auto options = juce::URL::InputStreamOptions (juce::URL::ParameterHandling::inAddress)
        .withExtraHeaders (headers)
        .withConnectionTimeoutMs (30000)
        .withStatusCode (&statusCode)
        .withResponseHeaders (&responseHeaders)
        .withNumRedirectsToFollow (5);

    auto stream = assetUrl.createInputStream (options);
    if (stream == nullptr)
    {
        outError = "Could not open " + assetUrl.toString (false);
        return {};
    }

    if (statusCode >= 400)
    {
        outError = "HTTP " + juce::String (statusCode);
        return {};
    }

    const auto total = stream->getTotalLength();

    targetFile.deleteFile();
    juce::FileOutputStream out (targetFile);
    if (! out.openedOk())
    {
        outError = "Cannot write to " + targetFile.getFullPathName();
        return {};
    }

    constexpr int chunkSize = 64 * 1024;
    juce::HeapBlock<char> buf (chunkSize);
    juce::int64 totalRead = 0;

    while (! stream->isExhausted())
    {
        const auto numRead = stream->read (buf, chunkSize);
        if (numRead <= 0)
            break;
        out.write (buf, (size_t) numRead);
        totalRead += numRead;

        if (total > 0 && onFraction)
            onFraction ((double) totalRead / (double) total);
    }
    out.flush();

    if (totalRead == 0)
    {
        outError = "Empty response body";
        return {};
    }

    return targetFile;
}

juce::File InstallManager::findSingleVst3Bundle (const juce::File& dir)
{
    juce::Array<juce::File> matches;
    dir.findChildFiles (matches, juce::File::findDirectories, false, "*.vst3");
    if (matches.size() == 1)
        return matches[0];

    // GitHub Actions Compress-Archive sometimes wraps content in an extra folder layer.
    // Recurse one level deep.
    juce::Array<juce::File> subDirs;
    dir.findChildFiles (subDirs, juce::File::findDirectories, false);
    for (auto& sub : subDirs)
    {
        juce::Array<juce::File> inner;
        sub.findChildFiles (inner, juce::File::findDirectories, false, "*.vst3");
        if (inner.size() == 1)
            return inner[0];
    }

    return {};
}

// ═══════════════════════════════════════════════════════════════════════════
// Sample libraries
// ═══════════════════════════════════════════════════════════════════════════

void InstallManager::runLibraryInstallJob (RegistryPlugin lib, ProgressCallback onProgress)
{
    auto postStage = [&] (InstallProgress::Stage s, juce::String msg, double frac = 0.0)
    {
        InstallProgress p;
        p.pluginId = lib.id;
        p.stage    = s;
        p.message  = std::move (msg);
        p.fraction = frac;
        post (onProgress, p);
    };

    auto fail = [&] (juce::String message, juce::String detail = {})
    {
        InstallProgress p;
        p.pluginId    = lib.id;
        p.stage       = InstallProgress::Stage::failed;
        p.message     = std::move (message);
        p.errorDetail = std::move (detail);
        post (onProgress, p);
    };

    const auto password = settings.getLibraryPassword();
    if (password.isEmpty())
    {
        fail ("No library password set.", "Enter it in Settings > Sample libraries, then Refresh.");
        return;
    }
    if (lib.libraryFiles.empty() || lib.latestVersion.isEmpty())
    {
        fail ("Library index unavailable.", lib.releaseError);
        return;
    }

    const auto root = settings.getLibrariesPath();
    const auto dest = root.getChildFile (lib.folderName);
    if (! dest.createDirectory())
    {
        fail ("Cannot create library folder.", dest.getFullPathName());
        return;
    }

    const auto stateFile = dest.getChildFile (kLibraryStateFile);
    const auto previous  = loadLibraryState (stateFile);
    auto record = previous;   // updated as files are verified/downloaded; saved even on failure

    // ── 1. Work out which files are missing or outdated ─────────────────────
    std::vector<const LibraryFile*> toDownload;
    juce::int64 bytesToDownload = 0;
    int checked = 0;
    const int numFiles = (int) lib.libraryFiles.size();

    for (auto& f : lib.libraryFiles)
    {
        if (shouldAbort())
            return;

        if ((++checked % 25) == 0 || checked == numFiles)
            postStage (InstallProgress::Stage::verifying,
                       "Checking files " + juce::String (checked) + "/" + juce::String (numFiles) + "…",
                       (double) checked / (double) numFiles);

        const auto local = libraryFileFor (dest, f.path);
        bool upToDate = false;

        if (local.existsAsFile() && local.getSize() == f.size)
        {
            auto it = previous.find (f.path);
            upToDate = (it != previous.end()) ? it->second == f.sha256      // we installed it: trust the record
                                              : sha256Of (local) == f.sha256; // unknown file (e.g. copied by hand): verify
        }

        if (upToDate)
        {
            record[f.path] = f.sha256;
        }
        else
        {
            toDownload.push_back (&f);
            bytesToDownload += f.size;
        }
    }

    // ── 2. Disk space ───────────────────────────────────────────────────────
    const juce::int64 margin = (juce::int64) 200 * 1000 * 1000;
    if (bytesToDownload > 0 && dest.getBytesFreeOnVolume() < bytesToDownload + margin)
    {
        fail ("Not enough disk space.",
              formatBytes (bytesToDownload) + " needed on " + root.getFullPathName()
                  + ", " + formatBytes (dest.getBytesFreeOnVolume()) + " free.");
        return;
    }

    // ── 3. Download what changed ────────────────────────────────────────────
    const auto authHeader = RegistryClient::libraryAuthHeader (password);
    const auto baseUrl    = lib.indexUrl.upToLastOccurrenceOf ("/", true, false);
    const int  numToGet   = (int) toDownload.size();
    juce::int64 bytesDone = 0;
    int lastPermille = -1;
    int index = 0;

    for (auto* f : toDownload)
    {
        ++index;
        const auto local = libraryFileFor (dest, f->path);
        const auto part  = local.getSiblingFile (local.getFileName() + ".part");
        local.getParentDirectory().createDirectory();

        const auto base = bytesDone;
        auto onBytes = [&] (juce::int64 fileBytes)
        {
            const double frac = bytesToDownload > 0 ? (double) (base + fileBytes) / (double) bytesToDownload : 1.0;
            const int permille = juce::roundToInt (frac * 1000.0);
            if (permille == lastPermille)
                return;
            lastPermille = permille;
            postStage (InstallProgress::Stage::downloading,
                       "Downloading " + juce::String (index) + "/" + juce::String (numToGet)
                           + " — " + juce::String (frac * 100.0, 1) + "% of " + formatBytes (bytesToDownload),
                       frac);
        };

        juce::String err;
        const bool ok = downloadResumable (juce::URL (baseUrl + encodeUrlPath (f->path)),
                                           part, f->size, authHeader, onBytes, err);
        if (! ok)
        {
            saveLibraryState (stateFile, record);
            if (! shouldAbort())
                fail ("Download failed: " + f->path, err + "\n\nClick Install/Update again to resume.");
            return;
        }

        if (f->size > (juce::int64) 50 * 1000 * 1000)   // only worth a message for big files
            postStage (InstallProgress::Stage::downloading,
                       "Verifying " + f->path + "…",
                       bytesToDownload > 0 ? (double) (bytesDone + f->size) / (double) bytesToDownload : 1.0);
        if (sha256Of (part) != f->sha256)
        {
            part.deleteFile();
            saveLibraryState (stateFile, record);
            fail ("Checksum mismatch: " + f->path,
                  "The file was corrupted or changed on the server during the download. Try again.");
            return;
        }

        if ((local.exists() && ! local.deleteFile()) || ! part.moveFileTo (local))
        {
            saveLibraryState (stateFile, record);
            fail ("Cannot replace " + f->path,
                  "Close DecentSampler / your DAW if it is using this library, then try again.\n"
                      + local.getFullPathName());
            return;
        }

        record[f->path] = f->sha256;
        bytesDone += f->size;
    }

    // ── 4. Remove files dropped from the library (only ones we installed) ───
    std::set<juce::String> current;
    for (auto& f : lib.libraryFiles)
        current.insert (f.path);

    for (auto it = record.begin(); it != record.end(); )
    {
        if (current.count (it->first) == 0)
        {
            auto stale = libraryFileFor (dest, it->first);
            stale.deleteFile();

            // prune now-empty parent folders, never above the library root
            for (auto dir = stale.getParentDirectory();
                 dir != dest && dir.isAChildOf (dest) && dir.getNumberOfChildFiles (juce::File::findFilesAndDirectories) == 0;
                 dir = dir.getParentDirectory())
                dir.deleteFile();

            it = record.erase (it);
        }
        else
        {
            ++it;
        }
    }

    if (! saveLibraryState (stateFile, record))
    {
        fail ("Could not write library state.", stateFile.getFullPathName());
        return;
    }

    tracker.recordInstall (lib.id, lib.latestVersion, dest);

    InstallProgress done;
    done.pluginId = lib.id;
    done.stage    = InstallProgress::Stage::done;
    done.message  = numToGet == 0 ? "Already up to date (v" + lib.latestVersion + ")"
                                  : "Installed v" + lib.latestVersion + " (" + juce::String (numToGet)
                                        + " file" + (numToGet == 1 ? "" : "s") + ", " + formatBytes (bytesToDownload) + ")";
    post (onProgress, done);
}

bool InstallManager::downloadResumable (const juce::URL& url,
                                        const juce::File& part,
                                        juce::int64 expectedSize,
                                        const juce::String& authHeader,
                                        std::function<void (juce::int64)> onBytes,
                                        juce::String& outError)
{
    juce::int64 existing = part.existsAsFile() ? part.getSize() : 0;
    if (existing > expectedSize)
    {
        part.deleteFile();
        existing = 0;
    }

    if (existing == expectedSize)   // already complete (or empty file): caller verifies the hash
    {
        if (! part.existsAsFile() && ! part.create())
        {
            outError = "Cannot create " + part.getFullPathName();
            return false;
        }
        onBytes (existing);
        return true;
    }

    juce::String headers;
    headers << "User-Agent: " << kUserAgent << "\r\n";
    headers << authHeader;
    if (existing > 0)
        headers << "Range: bytes=" << existing << "-\r\n";

    int statusCode = 0;
    auto options = juce::URL::InputStreamOptions (juce::URL::ParameterHandling::inAddress)
        .withExtraHeaders (headers)
        .withConnectionTimeoutMs (30000)
        .withStatusCode (&statusCode)
        .withNumRedirectsToFollow (5);

    auto stream = url.createInputStream (options);
    if (stream == nullptr)
    {
        outError = "Could not connect to " + url.toString (false);
        return false;
    }
    if (statusCode == 401)
    {
        outError = "Wrong library password (HTTP 401).";
        return false;
    }
    if (statusCode >= 400)
    {
        outError = "HTTP " + juce::String (statusCode) + " for " + url.toString (false);
        return false;
    }
    if (statusCode != 206)
        existing = 0;   // server ignored the Range header: start over

    {
        juce::FileOutputStream out (part);   // opens positioned at the end of the file
        if (! out.openedOk())
        {
            outError = "Cannot write to " + part.getFullPathName();
            return false;
        }
        if (existing == 0)
        {
            out.setPosition (0);
            out.truncate();
        }

        constexpr int chunkSize = 1024 * 1024;
        juce::HeapBlock<char> buf (chunkSize);
        juce::int64 written = existing;

        while (! stream->isExhausted())
        {
            if (shouldAbort())
                return false;

            const auto numRead = stream->read (buf, chunkSize);
            if (numRead <= 0)
                break;
            if (! out.write (buf, (size_t) numRead))
            {
                outError = "Write error (disk full?) on " + part.getFullPathName();
                return false;
            }
            written += numRead;
            onBytes (written);
        }
        out.flush();
        if (out.getStatus().failed())
        {
            outError = out.getStatus().getErrorMessage();
            return false;
        }
    }

    if (part.getSize() != expectedSize)
    {
        outError = "Connection interrupted (" + formatBytes (part.getSize()) + " of "
                 + formatBytes (expectedSize) + ").";
        return false;
    }
    return true;
}

// ── Agent skills packages (Claude Code, Gemini) ─────────────────────────────
//
// A skills package is a zip whose top folder holds skill folders (each with a SKILL.md)
// and, optionally, files for a common folder (shared CLAUDE.md, work and config folders).
// - every skill folder is merge-copied into ~/.claude/skills (Claude Code) and
//   ~/.agents/skills (shared folder of Antigravity and Gemini CLI): all read the same SKILL.md format;
// - the whole package is merge-copied into the package dir (manifest install_dir).
// Merge copies never delete what the user added. The package dir keeps two lists, the
// skills and the files the package delivered, so an update removes only files dropped
// from the package and an uninstall removes only what the manager put there.

namespace
{
constexpr const char* kInstalledSkillsFile = ".shp-installed-skills.txt";
constexpr const char* kPackageFilesFile    = ".shp-package-files.txt";
constexpr const char* kLegacySkillsFile    = "installed-skills.txt";   // manager 0.2.2

juce::StringArray readList (const juce::File& f)
{
    juce::StringArray lines;
    lines.addLines (f.loadFileAsString());
    lines.trim();
    lines.removeEmptyStrings();
    return lines;
}

// Relative path from the list → file inside root, or {} if it would leave root.
juce::File childFromList (const juce::File& root, const juce::String& rel)
{
    if (rel.isEmpty() || rel.contains ("..") || rel.containsChar (':')
        || rel.startsWithChar ('/') || rel.startsWithChar ('\\'))
        return {};
    const auto f = root.getChildFile (rel.replaceCharacter ('\\', '/'));
    return f.isAChildOf (root) ? f : juce::File();
}

// Deletes empty folders under root, deepest first (root itself is kept).
void removeEmptyDirs (const juce::File& root)
{
    juce::Array<juce::File> dirs;
    root.findChildFiles (dirs, juce::File::findDirectories, true);
    std::sort (dirs.begin(), dirs.end(), [] (const juce::File& a, const juce::File& b)
    {
        return a.getFullPathName().length() > b.getFullPathName().length();
    });
    for (auto& d : dirs)
        if (d.getNumberOfChildFiles (juce::File::findFilesAndDirectories) == 0)
            d.deleteFile();
}
}

juce::File InstallManager::getClaudeSkillsDir()
{
    const auto configDir = juce::SystemStats::getEnvironmentVariable ("CLAUDE_CONFIG_DIR", {}).trim();
    if (configDir.isNotEmpty() && juce::File::isAbsolutePath (configDir))
        return juce::File (configDir).getChildFile ("skills");

    return juce::File::getSpecialLocation (juce::File::userHomeDirectory)
        .getChildFile (".claude")
        .getChildFile ("skills");
}

juce::File InstallManager::getSharedAgentSkillsDir()
{
    return juce::File::getSpecialLocation (juce::File::userHomeDirectory)
        .getChildFile (".agents")
        .getChildFile ("skills");
}

juce::Array<juce::File> InstallManager::getAgentSkillsDirs()
{
    return { getClaudeSkillsDir(), getSharedAgentSkillsDir() };
}

juce::File InstallManager::getLegacyPackageDir (const juce::String& slug)
{
    return VersionTracker::getStateFile().getParentDirectory()
        .getChildFile ("packages")
        .getChildFile (sanitize (slug));
}

juce::File InstallManager::getPackageDir (const RegistryPlugin& plugin)
{
    if (plugin.installDir.isNotEmpty())
        return juce::File (plugin.installDir);
    return getLegacyPackageDir (plugin.slug);
}

juce::Array<juce::File> InstallManager::findSkillDirs (const juce::File& dir)
{
    juce::Array<juce::File> skillFiles;
    dir.findChildFiles (skillFiles, juce::File::findFiles, true, "SKILL.md");

    juce::Array<juce::File> skillDirs;
    for (auto& f : skillFiles)
    {
        const auto parent = f.getParentDirectory();
        if (parent == dir)
            continue;   // a SKILL.md at the archive root has no folder name to install under

        bool nested = false;
        for (auto& other : skillFiles)
        {
            const auto otherDir = other.getParentDirectory();
            if (otherDir != parent && otherDir != dir && parent.isAChildOf (otherDir))
            {
                nested = true;   // e.g. an example SKILL.md inside another skill
                break;
            }
        }

        if (! nested)
            skillDirs.addIfNotAlreadyThere (parent);
    }
    return skillDirs;
}

juce::String InstallManager::installClaudeSkills (const RegistryPlugin& plugin,
                                                  const juce::File& extractDir,
                                                  juce::String& outDetail)
{
    const auto skillDirs = findSkillDirs (extractDir);
    if (skillDirs.isEmpty())
    {
        outDetail = "No folder containing a SKILL.md in the archive.";
        return "Skills not found in archive.";
    }

    for (auto& src : skillDirs)
    {
        if (sanitize (src.getFileName()) != src.getFileName())
        {
            outDetail = "Unexpected skill folder name: " + src.getFileName();
            return "Invalid skills package.";
        }
    }

    // Package root: the single top-level folder of the archive, if there is one.
    auto packageRoot = extractDir;
    {
        juce::Array<juce::File> top;
        extractDir.findChildFiles (top, juce::File::findFilesAndDirectories, false);
        if (top.size() == 1 && top[0].isDirectory())
            packageRoot = top[0];
    }

    // ── 1. Skills → ~/.claude/skills and ~/.agents/skills ───────────────────
    juce::StringArray installed;
    for (auto& skillsRoot : getAgentSkillsDirs())
    {
        if (! skillsRoot.createDirectory())
        {
            outDetail = skillsRoot.getFullPathName();
            return "Could not create the skills folder " + skillsRoot.getFullPathName() + ".";
        }

        for (auto& src : skillDirs)
        {
            const auto dest = skillsRoot.getChildFile (src.getFileName());
            if (! src.copyDirectoryTo (dest))
            {
                outDetail = "Target: " + dest.getFullPathName()
                          + "\nA file may be open in another program.";
                return "Copy failed for skill " + src.getFileName() + ".";
            }
            installed.addIfNotAlreadyThere (src.getFileName());
        }
    }

    // ── 2. Package content → package dir ────────────────────────────────────
    const auto packageDir = getPackageDir (plugin);
    const auto legacyDir  = getLegacyPackageDir (plugin.slug);

    if (! packageDir.createDirectory())
    {
        outDetail = packageDir.getFullPathName();
        return "Could not create " + packageDir.getFullPathName() + ".";
    }

    // Previous lists (this layout, or the 0.2.2 one under %APPDATA%).
    auto previousSkills = readList (packageDir.getChildFile (kInstalledSkillsFile));
    previousSkills.mergeArray (readList (legacyDir.getChildFile (kLegacySkillsFile)));
    const auto previousFiles = readList (packageDir.getChildFile (kPackageFilesFile));

    juce::Array<juce::File> files;
    packageRoot.findChildFiles (files, juce::File::findFiles, true);

    juce::StringArray packageFiles;
    for (auto& f : files)
    {
        const auto rel  = f.getRelativePathFrom (packageRoot).replaceCharacter ('\\', '/');
        const auto dest = packageDir.getChildFile (rel);
        dest.getParentDirectory().createDirectory();
        if (! f.copyFileTo (dest))
        {
            outDetail = "Target: " + dest.getFullPathName()
                      + "\nA file may be open in another program.";
            return "Copy failed in " + packageDir.getFullPathName() + ".";
        }
        packageFiles.add (rel);
    }

    // Files the previous version delivered and this one no longer does.
    for (auto& rel : previousFiles)
        if (! packageFiles.contains (rel, true))
            if (auto f = childFromList (packageDir, rel); f.existsAsFile())
                f.deleteFile();

    // Skills dropped by a newer package stay listed, so uninstall still removes them.
    installed.mergeArray (previousSkills);
    installed.removeEmptyStrings();

    packageDir.getChildFile (kInstalledSkillsFile).replaceWithText (installed.joinIntoString ("\n"));
    packageDir.getChildFile (kPackageFilesFile).replaceWithText (packageFiles.joinIntoString ("\n"));

    // The 0.2.2 copy under %APPDATA% is superseded once the package has its own folder.
    if (legacyDir != packageDir && legacyDir.isDirectory())
        legacyDir.deleteRecursively();

    tracker.recordInstall (plugin.id, plugin.latestVersion, packageDir);
    return {};
}

void InstallManager::uninstallSkills (RegistryPlugin plugin, ProgressCallback onProgress)
{
    pool.addJob ([this, plugin = std::move (plugin), onProgress = std::move (onProgress)]() mutable
    {
        InstallProgress p; p.pluginId = plugin.id; p.stage = InstallProgress::Stage::copying;
        p.message = "Removing skills…";
        post (onProgress, p);

        auto packageDir = getPackageDir (plugin);
        if (auto entry = tracker.get (plugin.id))
            packageDir = juce::File (entry->installPath);
        const auto legacyDir = getLegacyPackageDir (plugin.slug);

        auto names = readList (packageDir.getChildFile (kInstalledSkillsFile));
        names.mergeArray (readList (packageDir.getChildFile (kLegacySkillsFile)));
        names.mergeArray (readList (legacyDir.getChildFile (kLegacySkillsFile)));

        bool ok = true;
        for (auto& skillsRoot : getAgentSkillsDirs())
        {
            for (auto& name : names)
            {
                if (sanitize (name) != name || name == "." || name == "..")
                    continue;   // never follow an odd name out of the skills folder

                const auto dir = skillsRoot.getChildFile (name);
                if (dir.isDirectory() && dir.getChildFile ("SKILL.md").existsAsFile())
                    ok = dir.deleteRecursively() && ok;
            }
        }

        if (packageDir == legacyDir)
        {
            // Manager-owned copy under %APPDATA%: nothing of the user's in there.
            if (packageDir.isDirectory())
                ok = packageDir.deleteRecursively() && ok;
        }
        else if (packageDir.isDirectory())
        {
            // Common folder: remove only the files the package delivered. Work files,
            // per-PC config and the user's own notes stay.
            for (auto& rel : readList (packageDir.getChildFile (kPackageFilesFile)))
                if (auto f = childFromList (packageDir, rel); f.existsAsFile())
                    ok = f.deleteFile() && ok;

            packageDir.getChildFile (kInstalledSkillsFile).deleteFile();
            packageDir.getChildFile (kPackageFilesFile).deleteFile();
            removeEmptyDirs (packageDir);
            if (packageDir.getNumberOfChildFiles (juce::File::findFilesAndDirectories) == 0)
                packageDir.deleteFile();

            if (legacyDir.isDirectory())
                legacyDir.deleteRecursively();
        }

        tracker.recordUninstall (plugin.id);

        InstallProgress done; done.pluginId = plugin.id;
        done.stage   = ok ? InstallProgress::Stage::done : InstallProgress::Stage::failed;
        done.message = ok ? "Uninstalled." : "Could not delete every installed file.";
        if (! ok) done.errorDetail = "Close your AI agents and anything using their skills folders or "
                                   + packageDir.getFullPathName() + ", then retry.";
        post (onProgress, done);
    });
}
