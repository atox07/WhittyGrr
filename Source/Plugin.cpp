#include "fp_cplug.h"
#include "WaveLoader.h"
#include "Engine.h"
#include <juce_gui_extra/juce_gui_extra.h>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>

namespace {
constexpr int W = 520, H = 470, N = 9;
struct Def { const char* name; double lo, hi, step, def; };
const Def kDefs[N] = {
    {"Limite senza stretch (s)", .02, 2, .001, .167}, {"Zona: inizio", .05, .9, .01, .25},
    {"Zona: fine", .1, .95, .01, .45}, {"Entrata grr (s dalla fine)", .05, 1.5, .01, .5},
    {"Dissolvenza (s)", .01, 1, .01, .2}, {"Volume grr", 0, 3, .01, 1},
    {"Sustain sotto il grr", 0, 1, .01, .15}, {"Prima nota (60 = C5)", 0, 127, 1, 60},
    {"Fette uguali (0 = automatico)", 0, 64, 1, 0}};
char kName[] = "WhittyGrr";
TFruityPlugInfo kInfo = {CurrentSDKVersion, kName, kName, FPF_Type_FullGen, 0, 0, 0};
struct State { uint32_t magic = 0x57475231; double v[N]{}; wchar_t chroma[512]{}, grr[512]{}; };
}

class Plugin final : public TCPPFruityPlug {
public:
    struct Voice { intptr_t tag; PVoiceParams params; grr::Audio audio, tail; size_t at = 0;
                   bool live = false, released = false, done = false; };
    std::mutex mutex;
    double value[N];
    std::shared_ptr<const WaveData> chroma, growl;
    std::vector<AudioSlice> slices;
    std::wstring chromaPath, grrPath;
    std::vector<std::unique_ptr<Voice>> voices;
    std::unique_ptr<juce::ScopedJuceInitialiser_GUI> gui;
    std::unique_ptr<juce::Component> view;
    int rate = 44100;
    std::atomic<float> samplesPerTick{0};
    std::atomic<int> channelPitch{0};

    Plugin(TPluginTag tag, TFruityPlugHost* host) : TCPPFruityPlug(tag, host, nullptr) {
        Info = &kInfo;
        for (int i = 0; i < N; ++i) value[i] = kDefs[i].def;
    }
    void slice() { // caller holds mutex
        slices.clear();
        const int count = int(value[8]);
        if (chroma) slices = sliceWav(*chroma, count > 0, count > 0 ? count : 12);
    }
    bool load(const std::wstring& path, bool isGrr) {
        auto wav = std::make_shared<WaveData>(); std::string error;
        if (path.empty() || !readWav(path, *wav, error)) return false;
        std::lock_guard<std::mutex> lock(mutex);
        if (isGrr) { growl = wav; grrPath = path; }
        else { chroma = wav; chromaPath = path; slice(); }
        return true;
    }
    void set(int i, double v) {
        std::lock_guard<std::mutex> lock(mutex);
        value[i] = std::clamp(v, kDefs[i].lo, kDefs[i].hi);
        if (i == 8) slice();
    }
    void _stdcall DestroyObject() override;
    intptr_t _stdcall Dispatcher(intptr_t id, intptr_t index, intptr_t val) override;
    int _stdcall ProcessEvent(int id, int val, int flags) override {
        if (id == FPE_MIDI_Pitch) channelPitch = val;
        return TCPPFruityPlug::ProcessEvent(id, val, flags);
    }
    void _stdcall GetName(int, int, int, char* name) override { if (name) name[0] = 0; }

    TVoiceHandle _stdcall TriggerVoice(PVoiceParams params, intptr_t tag) override {
        if (!params) return FVH_Null;
        const int ticks = PlugHost->Voice_ProcessEvent(tag, FPV_GetLength, 0, 0);
        auto v = std::make_unique<Voice>(); v->tag = tag; v->params = params;
        std::shared_ptr<const WaveData> wav, g; AudioSlice s{}; double v_[N]; int index = 0;
        const double cents = params->FinalLevels.Pitch;
        {
            std::lock_guard<std::mutex> lock(mutex);
            std::copy(value, value + N, v_); wav = chroma; g = growl;
            const int note = 60 + int(std::lround((cents - channelPitch.load()) / 100.0));
            if (!slices.empty()) { index = std::clamp(note - int(v_[7]), 0, int(slices.size()) - 1); s = slices[index]; }
        }
        if (wav && s.end > s.begin) {
            // semitones between the requested pitch and the slice actually used
            const double semis = 60 + cents/100.0 - (int(v_[7]) + index);
            const auto sample = grr::resample(wav->stereo.data() + 2*s.begin, s.end - s.begin,
                double(wav->sampleRate) / rate * std::exp2(semis/12));
            grr::Audio gr; // the grr is never transposed
            if (g) gr = grr::resample(g->stereo.data(), g->frames(), double(g->sampleRate) / rate);
            const grr::Params p{v_[0], v_[1], std::max(v_[2], v_[1] + .02), v_[3], v_[4], v_[5], v_[6]};
            const int length = ticks > 0 ? int(ticks * double(samplesPerTick.load())) : 0;
            if (length > 0) v->audio = grr::renderNote(sample, gr, length, rate, p);
            else { // live playing: length unknown, grr starts at key release
                v->live = true;
                v->audio = grr::body(sample, rate * 20, rate, p);
                v->tail = std::move(gr);
            }
        }
        std::lock_guard<std::mutex> lock(mutex);
        voices.push_back(std::move(v));
        return reinterpret_cast<TVoiceHandle>(voices.back().get());
    }
    void _stdcall Voice_Release(TVoiceHandle h) override {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& v : voices) {
            if (reinterpret_cast<TVoiceHandle>(v.get()) != h) continue;
            v->released = true;
            if (!v->live) continue;
            v->live = false;
            const size_t n = std::max<size_t>(v->tail.size(), rate/100);
            if (v->at + n < v->audio.size()) v->audio.resize(v->at + n);
            const size_t start = v->at < v->audio.size() ? v->audio.size() - v->at : 0;
            for (size_t i = 0; i < start; ++i) {
                const float x = float(std::min(1.0, i / (rate * .05)));
                auto& d = v->audio[v->at + i];
                const float keep = v->tail.empty() ? 1 - float(i)/start : 1 - .85f*x;
                d = {d.l*keep, d.r*keep};
                if (i < v->tail.size()) { d.l += v->tail[i].l * float(value[5]) * x; d.r += v->tail[i].r * float(value[5]) * x; }
            }
            grr::declick(v->audio, rate);
        }
    }
    void _stdcall Voice_Kill(TVoiceHandle h) override {
        std::lock_guard<std::mutex> lock(mutex);
        std::erase_if(voices, [h](auto& v) { return reinterpret_cast<TVoiceHandle>(v.get()) == h; });
    }
    void _stdcall Gen_Render(PWAV32FS out, int& length) override {
        std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
        if (!out || !lock.owns_lock()) { length = 0; return; }
        bool any = false; std::vector<intptr_t> finished;
        for (auto& v : voices) {
            const float vol = std::max(0.f, v->params->FinalLevels.Vol);
            const float pan = std::clamp(v->params->FinalLevels.Pan, -1.f, 1.f);
            for (int i = 0; i < length && v->at < v->audio.size(); ++i, ++v->at) {
                out[i][0] += v->audio[v->at].l * vol * (pan > 0 ? 1 - pan : 1);
                out[i][1] += v->audio[v->at].r * vol * (pan < 0 ? 1 + pan : 1);
                any = true;
            }
            if (!v->done && v->released && v->at >= v->audio.size()) { v->done = true; finished.push_back(v->tag); }
        }
        if (!any) length = 0;
        lock.unlock();
        for (auto tag : finished) PlugHost->Voice_Kill(tag, FALSE);
    }
    void _stdcall SaveRestoreState(IStream* stream, BOOL save) override {
        if (!stream) return;
        State s; ULONG got = 0;
        if (save) {
            std::lock_guard<std::mutex> lock(mutex);
            std::copy(value, value + N, s.v);
            wcsncpy_s(s.chroma, chromaPath.c_str(), _TRUNCATE);
            wcsncpy_s(s.grr, grrPath.c_str(), _TRUNCATE);
            stream->Write(&s, sizeof(s), nullptr);
            return;
        }
        if (FAILED(stream->Read(&s, sizeof(s), &got)) || got != sizeof(s) || s.magic != 0x57475231) return;
        s.chroma[511] = s.grr[511] = 0;
        for (int i = 0; i < N; ++i) set(i, s.v[i]);
        load(s.chroma, false); load(s.grr, true);
        view.reset();
    }
};

class View final : public juce::Component, public juce::FileDragAndDropTarget, private juce::Timer {
public:
    explicit View(Plugin& pl) : plugin(pl) {
        for (auto* b : {&chromaButton, &grrButton}) addAndMakeVisible(*b);
        chromaButton.onClick = [this] { choose(false); };
        grrButton.onClick = [this] { choose(true); };
        for (int i = 0; i < N; ++i) {
            auto& s = sliders[i];
            s.setRange(kDefs[i].lo, kDefs[i].hi, kDefs[i].step);
            s.setValue(plugin.value[i], juce::dontSendNotification);
            s.setTextBoxStyle(juce::Slider::TextBoxRight, false, 60, 20);
            s.onValueChange = [this, i] { plugin.set(i, sliders[i].getValue()); };
            addAndMakeVisible(s);
        }
        addAndMakeVisible(info);
        setSize(W, H); startTimerHz(4);
    }
    void paint(juce::Graphics& g) override {
        g.fillAll(juce::Colour(0xff17141c));
        g.setColour(juce::Colours::white);
        for (int i = 0; i < N; ++i) g.drawText(kDefs[i].name, 12, 60 + i*36, 190, 28, juce::Justification::centredLeft);
    }
    void resized() override {
        chromaButton.setBounds(12, 12, 242, 32); grrButton.setBounds(266, 12, 242, 32);
        for (int i = 0; i < N; ++i) sliders[i].setBounds(204, 60 + i*36, 304, 28);
        info.setBounds(12, 390, W - 24, 70);
    }
    bool isInterestedInFileDrag(const juce::StringArray& f) override { return f[0].endsWithIgnoreCase(".wav"); }
    void filesDropped(const juce::StringArray& f, int x, int) override { // left = chromatic, right = grr
        plugin.load(f[0].toWideCharPointer(), x > W/2);
    }
private:
    void timerCallback() override {
        juce::String c(plugin.chromaPath.c_str()), g(plugin.grrPath.c_str());
        info.setText("Chromatic: " + (c.isEmpty() ? juce::String("-") : juce::File(c).getFileName())
            + "  (" + juce::String(int(plugin.slices.size())) + " note trovate)\nGrr: "
            + (g.isEmpty() ? juce::String("-") : juce::File(g).getFileName()), juce::dontSendNotification);
    }
    void choose(bool isGrr) {
        chooser = std::make_unique<juce::FileChooser>("Scegli un WAV", juce::File(), "*.wav");
        chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
            [this, isGrr](const juce::FileChooser& fc) {
                if (fc.getResult().existsAsFile()) plugin.load(fc.getResult().getFullPathName().toWideCharPointer(), isGrr);
            });
    }
    Plugin& plugin;
    juce::TextButton chromaButton{"Carica chromatic"}, grrButton{"Carica grr"};
    juce::Slider sliders[N];
    juce::Label info;
    std::unique_ptr<juce::FileChooser> chooser;
};

void _stdcall Plugin::DestroyObject() {
    view.reset(); gui.reset(); EditorHandle = nullptr;
    TCPPFruityPlug::DestroyObject();
}
intptr_t _stdcall Plugin::Dispatcher(intptr_t id, intptr_t index, intptr_t val) {
    if (id == FPD_ShowEditor) {
        const auto parent = reinterpret_cast<HWND>(val);
        if (!parent || !::IsWindow(parent)) { if (view) view->setVisible(false); EditorHandle = nullptr; return 0; }
        if (!gui) gui = std::make_unique<juce::ScopedJuceInitialiser_GUI>();
        if (!view) view = std::make_unique<View>(*this);
        if (!view->isOnDesktop()) view->addToDesktop(0, parent);
        const auto hwnd = static_cast<HWND>(view->getPeer()->getNativeHandle());
        ::SetWindowLongPtrW(hwnd, GWL_STYLE, (::GetWindowLongPtrW(hwnd, GWL_STYLE) & ~WS_POPUP) | WS_CHILD | WS_CLIPCHILDREN);
        if (::GetParent(hwnd) != parent) ::SetParent(hwnd, parent);
        view->setVisible(true);
        ::SetWindowPos(hwnd, nullptr, 0, 0, W, H, SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW);
        EditorHandle = hwnd;
        return 0;
    }
    if (id == FPD_SetSampleRate && val >= 8000) {
        std::lock_guard<std::mutex> lock(mutex);
        rate = int(val); AudioRenderer.setSmpRate(rate);
        for (auto& v : voices) v->at = v->audio.size();
    }
    if (id == FPD_SetSamplesPerTick) { uint32_t bits = uint32_t(val); float f; std::memcpy(&f, &bits, 4); samplesPerTick = f; }
    if (id == FPD_Flush || id == FPD_SongPosChanged) {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& v : voices) v->at = v->audio.size();
    }
    return TCPPFruityPlug::Dispatcher(id, index, val);
}
extern "C" __declspec(dllexport) TFruityPlug* _stdcall CreatePlugInstance(TFruityPlugHost* host, TPluginTag tag) {
    return new Plugin(tag, host);
}
