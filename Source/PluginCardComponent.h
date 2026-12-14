#pragma once

#include <JuceHeader.h>
#include "PluginInfo.h"

class PluginCardComponent : public juce::Component
{
public:
    explicit PluginCardComponent (PluginInfo info);

    void paint (juce::Graphics&) override;
    void resized() override;
    void mouseEnter (const juce::MouseEvent&) override;
    void mouseExit  (const juce::MouseEvent&) override;

    void setRowIndex (int idx) { rowIndex = idx; repaint(); }

    const juce::String& getPluginId() const noexcept { return info.id; }

    // While an install/update/uninstall runs, the action button shows `label`
    // (e.g. "INSTALLING 45%") and fills with `fraction` (0..1; < 0 = no bar).
    void setBusy (const juce::String& label, double fraction);
    void clearBusy();
    bool isBusy() const noexcept { return busy; }

    void paintOverChildren (juce::Graphics&) override;

    std::function<void (const PluginInfo&)> onAction;

private:
    void showChangelog();

    PluginInfo info;
    int rowIndex  { 0 };
    bool hovered  { false };

    bool         busy { false };
    double       busyFraction { -1.0 };
    juce::String idleButtonText;
    juce::Colour idleTextColour, idleFillColour;

    juce::TextButton actionButton;
    juce::TextButton manualButton;
    juce::TextButton changelogButton;
    juce::Image logo;
};
