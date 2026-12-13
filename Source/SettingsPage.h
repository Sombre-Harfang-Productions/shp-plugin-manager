#pragma once

#include <JuceHeader.h>
#include "Settings.h"
#include "UpdateChecker.h"
#include "ChangelogDialog.h"

class SettingsPage : public juce::Component
{
public:
    explicit SettingsPage (Settings& settings);

    void paint (juce::Graphics&) override;
    void resized() override;

    std::function<void()> onClose;
    std::function<void()> onSettingsChanged;

private:
    void applyToUi();
    void saveFromUi();
    void pickCustomDir();
    void pickLibrariesDir();

    Settings& settings;

    juce::Label    pathLabel        { {}, "INSTALL LOCATION" };
    juce::ToggleButton scopeUserBtn { "User (no UAC)" };
    juce::ToggleButton scopeSysBtn  { "System (Program Files, needs UAC)" };
    juce::ToggleButton scopeCustBtn { "Custom path" };
    juce::Label    customPathDisplay;
    juce::TextButton browseBtn      { "Browse..." };

    juce::Label      libLabel        { {}, "SAMPLE LIBRARIES (DECENTSAMPLER)" };
    juce::Label      libPathDisplay;
    juce::TextButton libBrowseBtn    { "Browse..." };
    juce::Label      libPasswordLabel { {}, "Password" };
    juce::TextEditor libPasswordEditor;

    juce::TextButton changelogBtn { "Changelog" };
    juce::TextButton saveBtn      { "Save" };
    juce::TextButton closeBtn     { "Back" };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (SettingsPage)
};
