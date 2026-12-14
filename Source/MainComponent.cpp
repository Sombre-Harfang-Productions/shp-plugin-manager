#include "MainComponent.h"
#include "Theme.h"
#include <BinaryData.h>

using namespace shp::theme;

namespace
{
constexpr int kHeaderHeight = 74;
constexpr int kCardHeight   = 56;
constexpr int kCardGap      = 4;
constexpr int kFooterHeight = 34;
constexpr int kSidePadding  = 24;
}

class MainComponent::CardList : public juce::Component
{
public:
    void setPlugins (std::vector<PluginInfo> infos,
                     std::function<void (const PluginInfo&)> onAction)
    {
        cards.clear();
        int idx = 0;
        for (auto& info : infos)
        {
            auto card = std::make_unique<PluginCardComponent> (std::move (info));
            card->setRowIndex (idx++);
            card->onAction = onAction;
            addAndMakeVisible (*card);
            cards.push_back (std::move (card));
        }
        resized();
    }

    void resized() override
    {
        int y = 0;
        for (auto& c : cards)
        {
            c->setBounds (0, y, getWidth(), kCardHeight);
            y += kCardHeight + kCardGap;
        }
    }

    int preferredHeight() const
    {
        if (cards.empty()) return 0;
        return (int) cards.size() * (kCardHeight + kCardGap) - kCardGap;
    }

    int count() const { return (int) cards.size(); }

    PluginCardComponent* find (const juce::String& id) const
    {
        for (auto& c : cards)
            if (c->getPluginId() == id)
                return c.get();
        return nullptr;
    }

    template <typename Fn> void forEach (Fn&& fn) { for (auto& c : cards) fn (*c); }

private:
    std::vector<std::unique_ptr<PluginCardComponent>> cards;
};

MainComponent::MainComponent()
    : installer (settings, tracker)
{
    logo = juce::ImageCache::getFromMemory (BinaryData::shp_logo_v3_png,
                                            BinaryData::shp_logo_v3_pngSize);

    addAndMakeVisible (refreshButton);
    refreshButton.onClick = [this] { startFetch(); checkForManagerUpdate(); };

    addAndMakeVisible (settingsButton);
    settingsButton.onClick = [this] { showSettings (true); };

    addChildComponent (installAllButton);
    installAllButton.onClick = [this] { runBulkAction (false); };

    addChildComponent (updateAllButton);
    updateAllButton.setColour (juce::TextButton::buttonColourId, dust);
    updateAllButton.setColour (juce::TextButton::textColourOffId, juce::Colours::white);
    updateAllButton.onClick = [this] { runBulkAction (true); };

    cardList = std::make_unique<CardList>();
    viewport.setViewedComponent (cardList.get(), false);
    viewport.setScrollBarsShown (true, false);
    addAndMakeVisible (viewport);

    addChildComponent (updateButton);
    updateButton.setColour (juce::TextButton::buttonColourId,  updateAmber.withAlpha (0.10f));
    updateButton.setColour (juce::TextButton::textColourOffId, updateAmber);
    updateButton.onClick = [this]
    {
        if (pendingManagerUpdate.installerUrl.isEmpty())
            return;
        updateButton.setEnabled (false);
        updateButton.setButtonText ("Downloading…");
        UpdateChecker::downloadAndRunInstaller (pendingManagerUpdate,
            [this] (juce::String err)
            {
                updateButton.setEnabled (true);
                updateButton.setButtonText ("Update available");
                juce::NativeMessageBox::showAsync (juce::MessageBoxOptions()
                    .withIconType (juce::MessageBoxIconType::WarningIcon)
                    .withTitle ("Manager update failed")
                    .withMessage (err.isNotEmpty() ? err : juce::String ("Unknown error"))
                    .withButton ("OK"), nullptr);
            });
    };

    setSize (1050, 620);

    tracker.refresh();
    startFetch();
    checkForManagerUpdate();
    startTimer (60 * 1000); // re-check for manager update every 60 s
}

void MainComponent::timerCallback()
{
    checkForManagerUpdate();
}

void MainComponent::checkForManagerUpdate()
{
    const auto myVersion = juce::JUCEApplication::getInstance()->getApplicationVersion();
    updateChecker.check (myVersion, [this] (ManagerUpdateInfo info)
    {
        if (info.updateAvailable && info.installerUrl.isNotEmpty())
        {
            pendingManagerUpdate = std::move (info);
            updateButton.setButtonText ("UPDATE TO v" + pendingManagerUpdate.latestVersion);
            updateButton.setVisible (true);
            resized();
        }
        else
        {
            // Explicitly hide — covers the case where a previous check showed the button
            // but a subsequent check (e.g. after Refresh) confirms we are up to date.
            updateButton.setVisible (false);
            resized();
        }
    });
}

MainComponent::~MainComponent() = default;

void MainComponent::showSettings (bool show)
{
    if (show)
    {
        settingsPage = std::make_unique<SettingsPage> (settings);
        settingsPage->onClose = [this] { showSettings (false); };
        settingsPage->onSettingsChanged = [this]
        {
            registry.setManifestUrl (settings.getRegistryUrl());
            registry.setGithubToken (settings.getGithubToken());
            registry.setLibraryPassword (settings.getLibraryPassword());
            startFetch();
        };
        addAndMakeVisible (*settingsPage);
        viewport.setVisible (false);
        refreshButton.setVisible (false);
        settingsButton.setVisible (false);
        installAllButton.setVisible (false);
        updateAllButton.setVisible (false);
        resized();
    }
    else
    {
        settingsPage.reset();
        viewport.setVisible (true);
        refreshButton.setVisible (true);
        settingsButton.setVisible (true);
        refreshBulkButtons();
        resized();
        repaint();
    }
}

PluginInfo MainComponent::toPluginInfo (const RegistryPlugin& r) const
{
    PluginInfo info;
    info.id          = r.id;
    info.name        = r.name;
    info.description = r.description;

    if (auto installed = tracker.get (r.id))
        info.installedVersion = installed->version;

    if (r.latestVersion.isEmpty())
    {
        info.status       = info.installedVersion.isNotEmpty()
                                ? PluginInfo::Status::upToDate
                                : PluginInfo::Status::noRelease;
        info.errorMessage = r.releaseError;
    }
    else
    {
        info.latestVersion = r.latestVersion;

        if (info.installedVersion.isEmpty())
            info.status = PluginInfo::Status::notInstalled;
        else if (info.installedVersion == r.latestVersion)
            info.status = PluginInfo::Status::upToDate;
        else
            info.status = PluginInfo::Status::updateAvailable;
    }

    info.changelog = r.changelog;

    if (r.isLibrary)
    {
        juce::String extra;
        if (r.releaseError.isNotEmpty())
            extra = r.releaseError;
        else if (r.libraryTotalSize > 0)
            extra = juce::String ((double) r.libraryTotalSize / 1.0e9, 2) + " GB";

        info.description = "[Library] " + info.description
                         + (extra.isNotEmpty() ? juce::String::fromUTF8 ("  \xc2\xb7  ") + extra : juce::String());
    }

    if (r.isClaudeSkills)
        info.description = "[Claude Code / Gemini] " + info.description;

    juce::String targetVersion = info.installedVersion.isNotEmpty() ? info.installedVersion : info.latestVersion;
    if (targetVersion.isNotEmpty() && r.githubRepo.isNotEmpty())
    {
        // Manual asset: "<bundle or display name> - Manual v<ver>.pdf", spaces as dots.
        juce::String bundleBase = r.vst3BundleName.isNotEmpty() ? r.vst3BundleName : r.name;
        if (bundleBase.endsWithIgnoreCase(".vst3"))
            bundleBase = bundleBase.dropLastCharacters(5);
        
        juce::String assetName = bundleBase + " - Manual v" + targetVersion + ".pdf";
        assetName = assetName.replace(" ", ".");

        juce::String tag = r.tagPrefix.isNotEmpty() ? r.tagPrefix + targetVersion : "v" + targetVersion;
        info.manualUrl = "https://github.com/" + r.githubRepo + "/releases/download/" + tag + "/" + juce::URL::addEscapeChars(assetName, true);
    }

    return info;
}

void MainComponent::startFetch()
{
    loadState = LoadState::loading;
    loadStatusMessage = "Fetching registry…";
    refreshButton.setEnabled (false);
    cardList->setPlugins ({}, {});
    manifestByPluginId.clear();
    repaint();
    resized();

    registry.setManifestUrl (settings.getRegistryUrl());
    registry.setGithubToken (settings.getGithubToken());
    registry.setLibraryPassword (settings.getLibraryPassword());

    registry.fetch ([this] (RegistryFetchResult result)
    {
        rebuildFromResult (std::move (result));
    });
}

void MainComponent::rebuildFromResult (RegistryFetchResult result)
{
    refreshButton.setEnabled (true);

    if (! result.manifestOk)
    {
        loadState = LoadState::error;
        loadStatusMessage = "Registry unreachable: " + result.manifestError;
        cardList->setPlugins ({}, {});
        manifestByPluginId.clear();
        repaint();
        resized();
        return;
    }

    manifestByPluginId.clear();
    for (auto& r : result.plugins)
        manifestByPluginId[r.id] = r;

    rebuildCards();

    loadState = LoadState::loaded;
    loadStatusMessage = {};
    repaint();
    resized();
}

void MainComponent::rebuildCards()
{
    std::vector<PluginInfo> infos;
    infos.reserve (manifestByPluginId.size());
    installableCount = 0;
    updatableCount   = 0;
    installedCount   = 0;
    totalCount       = 0;

    for (auto& [id, r] : manifestByPluginId)
    {
        auto info = toPluginInfo (r);
        ++totalCount;
        if (info.status == PluginInfo::Status::notInstalled && ! r.isLibrary && ! r.isClaudeSkills) ++installableCount;
        if (info.status == PluginInfo::Status::updateAvailable) ++updatableCount;
        if (info.status == PluginInfo::Status::upToDate
            || info.status == PluginInfo::Status::updateAvailable) ++installedCount;
        infos.push_back (std::move (info));
    }

    cardList->setPlugins (std::move (infos),
                          [this] (const PluginInfo& i) { handleCardAction (i); });
    applyProgressToCards();
    refreshBulkButtons();
}

namespace
{
// Short label for the card's action button while a job runs; sets outFraction (< 0 = no bar).
juce::String busyLabelFor (const InstallProgress& p, double& outFraction)
{
    const auto pct = [&] { return juce::String (juce::roundToInt (p.fraction * 100.0)) + "%"; };
    outFraction = -1.0;

    switch (p.stage)
    {
        case InstallProgress::Stage::queued:      return "QUEUED";
        case InstallProgress::Stage::verifying:   outFraction = p.fraction; return "CHECKING " + pct();
        case InstallProgress::Stage::downloading: outFraction = p.fraction; return "INSTALLING " + pct();
        case InstallProgress::Stage::extracting:  return "EXTRACTING";
        case InstallProgress::Stage::copying:     return p.message.startsWith ("Removing") ? "REMOVING" : "INSTALLING";
        case InstallProgress::Stage::done:
        case InstallProgress::Stage::failed:      break;
    }
    return {};
}
}

void MainComponent::trackProgress (const InstallProgress& p)
{
    if (p.stage == InstallProgress::Stage::done || p.stage == InstallProgress::Stage::failed)
        activeJobs.erase (p.pluginId);
    else
        activeJobs[p.pluginId] = p;

    if (auto* card = cardList->find (p.pluginId))
    {
        auto it = activeJobs.find (p.pluginId);
        if (it == activeJobs.end())
        {
            card->clearBusy();
        }
        else
        {
            double frac = -1.0;
            const auto label = busyLabelFor (it->second, frac);
            card->setBusy (label, frac);
        }
    }
}

void MainComponent::applyProgressToCards()
{
    cardList->forEach ([this] (PluginCardComponent& card)
    {
        auto it = activeJobs.find (card.getPluginId());
        if (it == activeJobs.end())
            return;
        double frac = -1.0;
        const auto label = busyLabelFor (it->second, frac);
        card.setBusy (label, frac);
    });
}

void MainComponent::refreshBulkButtons()
{
    const bool showInstall = installableCount > 0;
    const bool showUpdate  = updatableCount   > 0;
    installAllButton.setVisible (showInstall);
    updateAllButton.setVisible (showUpdate);
    installAllButton.setEnabled (! bulkInProgress && showInstall);
    updateAllButton.setEnabled  (! bulkInProgress && showUpdate);
    installAllButton.setButtonText ("Install All (" + juce::String (installableCount) + ")");
    updateAllButton.setButtonText  ("Update All ("  + juce::String (updatableCount)   + ")");
}

void MainComponent::runBulkAction (bool updatesOnly)
{
    auto queue = std::make_shared<std::vector<juce::String>>();
    for (auto& [id, r] : manifestByPluginId)
    {
        auto info = toPluginInfo (r);
        if (! updatesOnly && r.isLibrary)
            continue;   // libraries are big: install them one by one, on purpose
        if (! updatesOnly && r.isClaudeSkills)
            continue;   // only useful with an AI agent: opt in one by one
        if (updatesOnly ? info.status == PluginInfo::Status::updateAvailable
                        : info.status == PluginInfo::Status::notInstalled)
            queue->push_back (id);
    }
    if (queue->empty())
        return;

    for (auto& id : *queue)
    {
        InstallProgress q; q.pluginId = id; q.stage = InstallProgress::Stage::queued;
        trackProgress (q);
    }

    bulkInProgress = true;
    refreshBulkButtons();
    installNext (queue);
}

void MainComponent::installNext (std::shared_ptr<std::vector<juce::String>> queue)
{
    if (queue->empty())
    {
        bulkInProgress = false;
        refreshBulkButtons();
        return;
    }
    auto id = queue->front();
    queue->erase (queue->begin());

    auto it = manifestByPluginId.find (id);
    if (it == manifestByPluginId.end())
    {
        installNext (queue);
        return;
    }
    const auto plugin = it->second;
    const auto name   = plugin.name;

    installer.install (plugin, [this, name, queue] (InstallProgress p)
    {
        trackProgress (p);
        loadStatusMessage = name + " — " + p.message;
        repaint();

        if (p.stage == InstallProgress::Stage::done)
        {
            tracker.refresh();
            rebuildCards();
            resized();
            installNext (queue);
        }
        else if (p.stage == InstallProgress::Stage::failed)
        {
            juce::NativeMessageBox::showAsync (juce::MessageBoxOptions()
                .withIconType (juce::MessageBoxIconType::WarningIcon)
                .withTitle ("Install failed")
                .withMessage (name + ": " + p.message
                              + (p.errorDetail.isNotEmpty() ? "\n\n" + p.errorDetail : juce::String()))
                .withButton ("OK"), nullptr);
            installNext (queue);
        }
    });
}

void MainComponent::handleCardAction (const PluginInfo& info)
{
    auto it = manifestByPluginId.find (info.id);
    if (it == manifestByPluginId.end())
    {
        juce::NativeMessageBox::showAsync (juce::MessageBoxOptions()
            .withIconType (juce::MessageBoxIconType::WarningIcon)
            .withTitle ("Internal error")
            .withMessage ("Plugin entry no longer in manifest cache. Try Refresh.")
            .withButton ("OK"), nullptr);
        return;
    }

    const auto& plugin = it->second;

    auto onProgress = [this, pluginName = plugin.name] (InstallProgress p)
    {
        trackProgress (p);
        loadStatusMessage = pluginName + " — " + p.message;
        repaint();

        if (p.stage == InstallProgress::Stage::done)
        {
            tracker.refresh();
            rebuildCards();
            resized();
            juce::Timer::callAfterDelay (2500, [this] { loadStatusMessage = {}; repaint(); });
        }
        else if (p.stage == InstallProgress::Stage::failed)
        {
            juce::NativeMessageBox::showAsync (juce::MessageBoxOptions()
                .withIconType (juce::MessageBoxIconType::WarningIcon)
                .withTitle ("Install failed")
                .withMessage (p.message + (p.errorDetail.isNotEmpty()
                                ? "\n\n" + p.errorDetail
                                : juce::String()))
                .withButton ("OK"), nullptr);
            loadStatusMessage = {};
            repaint();
        }
    };

    switch (info.status)
    {
        case PluginInfo::Status::notInstalled:
        case PluginInfo::Status::updateAvailable:
        {
            InstallProgress q; q.pluginId = info.id; q.stage = InstallProgress::Stage::queued;
            trackProgress (q);   // instant feedback; the job may wait behind another one
            installer.install (plugin, onProgress);
            break;
        }
        case PluginInfo::Status::upToDate:
            if (plugin.isLibrary)
            {
                const auto folder = tracker.get (info.id) ? tracker.get (info.id)->installPath
                                                          : settings.getLibrariesPath().getChildFile (plugin.folderName).getFullPathName();
                juce::NativeMessageBox::showAsync (juce::MessageBoxOptions()
                    .withIconType (juce::MessageBoxIconType::QuestionIcon)
                    .withTitle ("Uninstall " + plugin.name)
                    .withMessage ("Delete the library folder and all its samples?\n\n" + folder)
                    .withButton ("Delete")
                    .withButton ("Cancel")
                    .withAssociatedComponent (this),
                    [this, id = info.id, onProgress] (int buttonIndex)
                    {
                        if (buttonIndex == 0)
                            installer.uninstall (id, {}, onProgress);
                    });
                break;
            }
            if (plugin.isClaudeSkills)
            {
                installer.uninstallSkills (plugin, onProgress);
                break;
            }
            installer.uninstall (info.id, plugin.vst3BundleName, onProgress);
            break;
        case PluginInfo::Status::noRelease:
        case PluginInfo::Status::error:
            break;
    }
}

void MainComponent::paint (juce::Graphics& g)
{
    g.fillAll (background);

    if (settingsPage != nullptr)
        return;  // SettingsPage paints itself fullscreen

    auto fullBounds = getLocalBounds();

    // ── Header ───────────────────────────────────────────────────────────────
    auto header = fullBounds.removeFromTop (kHeaderHeight);
    g.setColour (surface);
    g.fillRect (header);
    g.setColour (railDark);
    g.drawHorizontalLine (header.getBottom() - 1, (float) header.getX(), (float) header.getRight());

    // Logo
    auto logoArea = header.removeFromLeft (kHeaderHeight).reduced (19);
    if (logo.isValid())
        g.drawImage (logo, logoArea.toFloat(), juce::RectanglePlacement::centred);

    // Title block (leave right side for buttons)
    auto titleArea = header.reduced (4, 0).withTrimmedRight (updateButton.isVisible() ? 420 : 228);

    g.setColour (bone);
    g.setFont (oswaldFont (19.0f, juce::Font::bold, 0.12f));
    g.drawText ("SHP PLUGIN MANAGER",
                titleArea.removeFromTop (juce::roundToInt (kHeaderHeight * 0.45f))
                         .withTrimmedTop (16),
                juce::Justification::bottomLeft, true);

    g.setColour (dimBone);
    g.setFont (monoFont (10.5f));
    auto subtitleRow = titleArea.removeFromTop (16);
    g.drawText ("Install, update, and manage your SHP VST3 suite and sample libraries",
                subtitleRow, juce::Justification::centredLeft, true);

    g.setColour (dust);
    g.setFont (monoFont (9.5f));
    g.drawText ("v" + juce::JUCEApplication::getInstance()->getApplicationVersion(),
                titleArea.removeFromTop (14),
                juce::Justification::centredLeft, true);

    // ── Footer ───────────────────────────────────────────────────────────────
    auto footer = getLocalBounds().removeFromBottom (kFooterHeight);
    g.setColour (surface);
    g.fillRect (footer);
    g.setColour (railDark);
    g.drawHorizontalLine (footer.getY(), (float) footer.getX(), (float) footer.getRight());

    g.setFont (monoFont (10.5f));
    const auto footerInner = footer.reduced (kSidePadding, 0);

    g.setColour (dust);
    g.drawText (juce::String (installedCount) + "/" + juce::String (totalCount) + " installed",
                footerInner, juce::Justification::centredLeft, true);

    if (updatableCount > 0)
    {
        g.setColour (updateAmber.withAlpha (0.70f));
        g.drawText (juce::String (updatableCount) + " update"
                    + (updatableCount == 1 ? "" : "s") + " available",
                    footerInner, juce::Justification::centredRight, true);
    }

    // ── Status / progress banner ─────────────────────────────────────────────
    if (loadState != LoadState::loaded || cardList->count() == 0 || loadStatusMessage.isNotEmpty())
    {
        auto bodyArea   = getLocalBounds().withTrimmedTop (kHeaderHeight)
                                          .withTrimmedBottom (kFooterHeight)
                                          .reduced (kSidePadding, 8);
        auto bannerArea = bodyArea.removeFromTop (26);

        auto msg = loadStatusMessage;
        if (msg.isEmpty())
        {
            switch (loadState)
            {
                case LoadState::idle:    msg = "Ready."; break;
                case LoadState::loading: msg = "Fetching registry\xe2\x80\xa6"; break;
                case LoadState::loaded:  msg = "No plugins in registry."; break;
                case LoadState::error:   msg = "Registry error."; break;
            }
        }

        const bool isError = loadState == LoadState::error;
        g.setColour ((isError ? blood : dust).withAlpha (0.18f));
        g.fillRoundedRectangle (bannerArea.toFloat(), 3.0f);
        g.setColour (isError ? blood.brighter (0.2f) : bone.withAlpha (0.75f));
        g.setFont (monoFont (10.5f));
        g.drawFittedText (msg, bannerArea.reduced (8, 2), juce::Justification::centredLeft, 1);
    }
}

void MainComponent::resized()
{
    if (settingsPage != nullptr)
    {
        settingsPage->setBounds (getLocalBounds());
        return;
    }

    auto bounds = getLocalBounds();
    auto header = bounds.removeFromTop (kHeaderHeight);
    bounds.removeFromBottom (kFooterHeight);

    // Header buttons — right-aligned, vertically centred
    auto headerButtons = header.reduced (12).removeFromRight (
        updateButton.isVisible() ? 420 : 228);
    headerButtons = headerButtons.withSizeKeepingCentre (headerButtons.getWidth(), 30);

    settingsButton.setBounds (headerButtons.removeFromRight (100));
    headerButtons.removeFromRight (8);
    refreshButton.setBounds (headerButtons.removeFromRight (100));
    if (updateButton.isVisible())
    {
        headerButtons.removeFromRight (8);
        updateButton.setBounds (headerButtons.removeFromRight (190));
    }

    bounds.reduce (kSidePadding, 8);

    // Reserve banner row when a message is shown
    const bool needBanner = loadState != LoadState::loaded
                         || cardList->count() == 0
                         || loadStatusMessage.isNotEmpty();
    if (needBanner)
        bounds.removeFromTop (32);

    if (installAllButton.isVisible() || updateAllButton.isVisible())
    {
        auto toolbar = bounds.removeFromTop (34);
        bounds.removeFromTop (6);
        if (updateAllButton.isVisible())
            updateAllButton.setBounds (toolbar.removeFromRight (160).withHeight (30));
        if (installAllButton.isVisible())
        {
            if (updateAllButton.isVisible())
                toolbar.removeFromRight (8);
            installAllButton.setBounds (toolbar.removeFromRight (160).withHeight (30));
        }
    }

    viewport.setBounds (bounds);
    cardList->setSize (bounds.getWidth() - viewport.getScrollBarThickness(),
                       cardList->preferredHeight());
}
