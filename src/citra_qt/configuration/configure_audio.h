// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <memory>
#include <QWidget>

namespace Ui {
class ConfigureAudio;
}

namespace ConfigurationShared {
enum class CheckState;
}

namespace Core {
class System;
}

class ConfigureAudio : public QWidget {
    Q_OBJECT

public:
    explicit ConfigureAudio(Core::System& system, bool is_powered_on, QWidget* parent = nullptr);
    ~ConfigureAudio() override;

    void ApplyConfiguration();
    void RetranslateUI();
    void SetConfiguration();

private:
    void UpdateAudioOutputDevices(int sink_index);
    void UpdateAudioInputDevices(int index);

    void SetOutputTypeFromSinkType();
    void SetOutputDeviceFromDeviceID();
    void SetInputTypeFromInputType();
    void SetInputDeviceFromDeviceID();
    void SetVolumeIndicatorText(int percentage);
    void SetHleFeaturesEnabled();
    void UpdateSurroundInfo();

    void SetupPerGameUI();

    ConfigurationShared::CheckState dsp_lle_jit;
    ConfigurationShared::CheckState audio_stretching;
    ConfigurationShared::CheckState realtime_audio;
    ConfigurationShared::CheckState simulate_headphones_plugged;
    Core::System& system;
    int sound_output_mode = 0;
    std::unique_ptr<Ui::ConfigureAudio> ui;
};
