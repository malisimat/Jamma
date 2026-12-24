#pragma once

#include "vst/IVstPlugin.h"

namespace test
{
    class InertVstPlugin : public vst::IVstPlugin
    {
    public:
        bool PreInit(const std::wstring&) override { return true; }
        bool Load(const std::wstring&, float, unsigned int, unsigned int, vst::HostedLayoutMode) override { return true; }
        void Unload() override {}
        void ProcessBlock(float*, int32_t) noexcept override {}
        void ProcessBlockStereo(float*, float*, int32_t) noexcept override {}
        void ProcessBlockMulti(float* const*, int32_t, int32_t) noexcept override {}
        void SetParameter(unsigned int, float) noexcept override {}
        float GetParameter(unsigned int) const noexcept override { return 0.0f; }
        void BeginMidiBlock(std::uint32_t, std::uint32_t) noexcept override {}
        void SendMidiEvent(const midi::MidiEvent&, bool) noexcept override {}
        bool OpenEditor(HWND) override { return false; }
        void CloseEditor() override {}
        utils::Size2d GetEditorSize() const noexcept override { return {}; }
        bool IsLoaded() const noexcept override { return true; }
        const std::string& Name() const noexcept override { return StateId(); }
        void SetBypassed(bool) noexcept override {}
        bool IsBypassed() const noexcept override { return false; }
    };
}
