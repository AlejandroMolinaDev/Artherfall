#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

#include "PluginProcessor.h"
#include "Presets/FactoryPresets.h"
#include "Presets/PresetManager.h"

// =============================================================================
//  Null-test harness for performance work (hidden tag "[.null]").
//
//  Renders a deterministic test signal (white noise, an impulse, a log sine
//  sweep and a silent tail) through a large set of scenarios that together
//  reach every DSP path: every factory preset, every module alone (defaults
//  and seeded random settings), parameter automation of the core / input /
//  output stages and of the chain (toggles, colour switches, freeze, quality,
//  reorders that change the latency), MIDI + host transport, other sample
//  rates and irregular block sizes.
//
//  Usage (see README / docs/PERF_AUDIT.md):
//    AETHERFALL_NULL_DIR=/path AETHERFALL_NULL_MODE=record  AetherfallTests "[.null]"
//    AETHERFALL_NULL_DIR=/path AETHERFALL_NULL_MODE=compare AetherfallTests "[.null]"
//  Optional: AETHERFALL_NULL_REPS=n (timing = best of n renders),
//            AETHERFALL_NULL_FILTER=substring (run only matching scenarios).
//
//  "record" writes one raw float file per scenario (interleaved L/R) and also
//  checks that two renders of the same build are bit-identical (otherwise the
//  harness itself would be meaningless). "compare" reports, per scenario, the
//  peak residual against the recorded reference in dBFS and fails above
//  -120 dBFS. Both modes print the processing time of each scenario.
// =============================================================================

using namespace aetherfall;

namespace
{
    constexpr double nullThresholdDb = -120.0;

    void setParam (AetherfallProcessor& p, PID pid, float real)
    {
        auto* prm = p.getValueTreeState().getParameter (juce::String (std::string (info (pid).id)));
        prm->setValueNotifyingHost (prm->convertTo0to1 (real));
    }

    void setParamNorm (AetherfallProcessor& p, PID pid, float norm)
    {
        auto* prm = p.getValueTreeState().getParameter (juce::String (std::string (info (pid).id)));
        prm->setValueNotifyingHost (norm);
    }

    /** Deterministic stereo test signal:
          0.0 - 1.0 s  white noise (L/R decorrelated, ~-10 dBFS peak)
          1.0 - 1.5 s  silence
          1.5 s        impulse (0.9)
          2.0 - 5.0 s  log sine sweep 20 Hz -> 20 kHz (0.5)
          5.0 - 6.5 s  silence (tails, freeze, feedback) */
    struct Signal
    {
        std::vector<float> l, r;
        int size() const { return (int) l.size(); }
    };

    Signal makeSignal (double sr)
    {
        const int total = (int) std::lround (6.5 * sr);
        Signal s;
        s.l.assign ((size_t) total, 0.0f);
        s.r.assign ((size_t) total, 0.0f);

        std::uint32_t x = 0x9E3779B9u;
        auto noise = [&x]
        {
            x ^= x << 13; x ^= x >> 17; x ^= x << 5;
            return (float) ((double) x / 2147483648.0 - 1.0);
        };

        const int noiseEnd = (int) sr;
        for (int i = 0; i < noiseEnd; ++i)
        {
            s.l[(size_t) i] = 0.3f * noise();
            s.r[(size_t) i] = 0.3f * noise();
        }

        const int imp = (int) std::lround (1.5 * sr);
        s.l[(size_t) imp] = 0.9f;
        s.r[(size_t) imp] = 0.9f;

        const int sweepStart = (int) std::lround (2.0 * sr), sweepLen = (int) std::lround (3.0 * sr);
        const double f0 = 20.0, f1 = 20000.0, T = 3.0, k = std::log (f1 / f0);
        for (int i = 0; i < sweepLen; ++i)
        {
            const double t = i / sr;
            const double ph = 2.0 * 3.141592653589793 * f0 * T / k * (std::exp (t / T * k) - 1.0);
            const auto v = (float) (0.5 * std::sin (ph));
            s.l[(size_t) (sweepStart + i)] = v;
            s.r[(size_t) (sweepStart + i)] = v;
        }
        return s;
    }

    /** Fixed tempo transport (120 BPM, 4/4, playing). */
    struct TestPlayHead final : juce::AudioPlayHead
    {
        double sr = 48000.0;
        juce::int64 samplePos = 0;

        juce::Optional<PositionInfo> getPosition() const override
        {
            PositionInfo info;
            info.setBpm (120.0);
            info.setTimeSignature (juce::AudioPlayHead::TimeSignature { 4, 4 });
            info.setTimeInSamples (samplePos);
            info.setPpqPosition ((double) samplePos / sr * 2.0);
            info.setIsPlaying (true);
            return info;
        }
    };

    struct Event
    {
        double timeSec;
        std::function<void (AetherfallProcessor&)> action;
    };

    struct Scenario
    {
        std::string name;
        double sampleRate = 48000.0;
        std::vector<int> blocks { 512 };
        std::function<void (AetherfallProcessor&)> setup;          // before prepareToPlay
        std::vector<Event> events;                                // block-accurate automation
        std::vector<std::pair<double, juce::MidiMessage>> midi;   // time (s), message
        bool transport = false;
    };

    juce::File presetScratchFolder()
    {
        auto dir = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("aetherfall_null_presets");
        dir.createDirectory();
        return dir;
    }

    std::vector<float> render (const Scenario& sc, double& seconds)
    {
        AetherfallProcessor p;
        const int maxBlock = *std::max_element (sc.blocks.begin(), sc.blocks.end());
        p.setPlayConfigDetails (2, 2, sc.sampleRate, maxBlock);
        p.getPresetManager().setUserFolder (presetScratchFolder());
        if (sc.setup)
            sc.setup (p);

        TestPlayHead ph;
        ph.sr = sc.sampleRate;
        if (sc.transport)
            p.setPlayHead (&ph);

        p.prepareToPlay (sc.sampleRate, maxBlock);

        const auto sig = makeSignal (sc.sampleRate);
        const int total = sig.size();
        std::vector<float> out ((size_t) total * 2);

        juce::AudioBuffer<float> buf (2, maxBlock);
        juce::MidiBuffer midi;
        size_t nextEvent = 0, nextMidi = 0, blockIndex = 0;
        juce::int64 ticks = 0;

        for (int pos = 0; pos < total;)
        {
            const int n = std::min (sc.blocks[blockIndex++ % sc.blocks.size()], total - pos);
            const double t0 = pos / sc.sampleRate, t1 = (pos + n) / sc.sampleRate;

            while (nextEvent < sc.events.size() && sc.events[nextEvent].timeSec <= t0)
                sc.events[nextEvent++].action (p);

            midi.clear();
            while (nextMidi < sc.midi.size() && sc.midi[nextMidi].first < t1)
            {
                const int offset = juce::jlimit (0, n - 1, (int) std::lround ((sc.midi[nextMidi].first - t0) * sc.sampleRate));
                midi.addEvent (sc.midi[nextMidi].second, offset);
                ++nextMidi;
            }

            buf.setSize (2, n, false, false, true);
            for (int i = 0; i < n; ++i)
            {
                buf.setSample (0, i, sig.l[(size_t) (pos + i)]);
                buf.setSample (1, i, sig.r[(size_t) (pos + i)]);
            }

            ph.samplePos = pos;
            const auto start = juce::Time::getHighResolutionTicks();
            p.processBlock (buf, midi);
            ticks += juce::Time::getHighResolutionTicks() - start;

            for (int i = 0; i < n; ++i)
            {
                out[(size_t) (pos + i) * 2]     = buf.getSample (0, i);
                out[(size_t) (pos + i) * 2 + 1] = buf.getSample (1, i);
            }
            pos += n;
        }

        p.setPlayHead (nullptr);
        seconds = juce::Time::highResolutionTicksToSeconds (ticks);
        return out;
    }

    // --- Scenario catalogue --------------------------------------------------
    const ModuleType heavyChain[] = { ModuleType::Spectral, ModuleType::Granular, ModuleType::Drone, ModuleType::Resonator,
                                      ModuleType::ShimmerDelay, ModuleType::MultiTap, ModuleType::ModFX, ModuleType::Saturator };

    void setChain (AetherfallProcessor& p, std::initializer_list<ModuleType> types)
    {
        auto order = chain::emptyOrder();
        size_t i = 0;
        for (auto t : types)
            if (i < order.size())
                order[i++] = t;
        p.setChainOrder (order);
    }

    void setHeavyChain (AetherfallProcessor& p)
    {
        auto order = chain::emptyOrder();
        for (size_t i = 0; i < 8; ++i)
            order[i] = heavyChain[i];
        p.setChainOrder (order);
    }

    std::string sanitizeName (std::string s)
    {
        for (auto& c : s)
            if (! std::isalnum ((unsigned char) c))
                c = '_';
        return s;
    }

    std::vector<Scenario> buildScenarios()
    {
        std::vector<Scenario> list;

        // 1) Every factory preset.
        const auto& bank = factoryPresets();
        for (int i = 0; i < (int) bank.size(); ++i)
        {
            Scenario sc;
            char prefix[32];
            std::snprintf (prefix, sizeof (prefix), "preset_%02d_", i);
            sc.name = prefix + sanitizeName (bank[(size_t) i].name);
            sc.setup = [i] (AetherfallProcessor& p) { p.getPresetManager().load (i); };
            list.push_back (std::move (sc));
        }

        // 2) Every module alone: defaults, then two seeded random settings
        //    (choices included, so every mode / shape / oversampling path runs).
        for (const auto& mi : moduleInfos)
        {
            const auto type = mi.type;
            Scenario def;
            def.name = "module_" + std::string (mi.id) + "_default";
            def.setup = [type] (AetherfallProcessor& p) { setChain (p, { type }); };
            list.push_back (std::move (def));

            for (int seed = 1; seed <= 2; ++seed)
            {
                Scenario sc;
                sc.name = "module_" + std::string (mi.id) + "_rand" + std::to_string (seed);
                sc.setup = [type, seed, mi] (AetherfallProcessor& p)
                {
                    setChain (p, { type });
                    juce::Random rng ((juce::int64) seed * 7919 + (juce::int64) type);
                    for (int pid = (int) mi.firstParam; pid <= (int) mi.lastParam; ++pid)
                        setParamNorm (p, (PID) pid, rng.nextFloat());
                    setParam (p, mi.mix, 0.5f + 0.5f * rng.nextFloat());
                };
                list.push_back (std::move (sc));
            }
        }

        // 3) Core automation: colours, freeze, quality, shimmer, sweeps.
        {
            Scenario sc;
            sc.name = "auto_core";
            sc.setup = [] (AetherfallProcessor& p)
            {
                setParam (p, PID::OutMix, 1.0f);
                setParam (p, PID::CoreShimmer, 0.5f);
            };
            for (int k = 0; k < 8; ++k)
                sc.events.push_back ({ 0.7 * k, [k] (AetherfallProcessor& p) { setParam (p, PID::CoreColor, (float) (k % 5)); } });
            for (int k = 0; k < 64; ++k)
                sc.events.push_back ({ 0.1 * k, [k] (AetherfallProcessor& p)
                {
                    setParam (p, PID::CoreSize, 0.5f + 0.45f * (float) std::sin (k * 0.37));
                    setParam (p, PID::CoreDecay, 2.0f + 1.5f * (float) std::sin (k * 0.23));
                    setParam (p, PID::CoreShimBlend, 0.5f + 0.5f * (float) std::sin (k * 0.51));
                    setParam (p, PID::CoreModDepth, 0.5f + 0.5f * (float) std::sin (k * 0.19));
                } });
            sc.events.push_back ({ 1.2, [] (AetherfallProcessor& p) { setParam (p, PID::GlobQuality, 0.0f); } });
            sc.events.push_back ({ 2.4, [] (AetherfallProcessor& p) { setParam (p, PID::GlobQuality, 2.0f); } });
            sc.events.push_back ({ 3.0, [] (AetherfallProcessor& p) { setParam (p, PID::CoreFreeze, 1.0f); } });
            sc.events.push_back ({ 4.1, [] (AetherfallProcessor& p) { setParam (p, PID::CoreFreeze, 0.0f); } });
            sc.events.push_back ({ 4.5, [] (AetherfallProcessor& p) { setParam (p, PID::CorePreSync, 1.0f); } });
            sc.events.push_back ({ 5.2, [] (AetherfallProcessor& p) { setParam (p, PID::CoreMix, 0.4f); } });
            list.push_back (std::move (sc));
        }

        // 4) Input / output stage automation (every on/off fade and curve).
        {
            Scenario sc;
            sc.name = "auto_io_stages";
            sc.setup = [] (AetherfallProcessor& p) { setChain (p, { ModuleType::Saturator }); };
            auto at = [&sc] (double t, PID pid, float v)
            {
                sc.events.push_back ({ t, [pid, v] (AetherfallProcessor& p) { setParam (p, pid, v); } });
            };
            at (0.0, PID::InGain, 6.0f);
            at (0.3, PID::InHPF, 200.0f);    at (0.9, PID::InHPF, 20.0f);
            at (0.5, PID::InLPF, 3000.0f);   at (1.4, PID::InLPF, 20000.0f);
            at (0.6, PID::InBassMono, 150.0f); at (2.5, PID::InBassMono, 0.0f);
            at (0.7, PID::InDrive, 0.6f);    at (3.5, PID::InDrive, 0.0f);
            at (0.2, PID::OutGlueOn, 1.0f);  at (0.2, PID::OutGlueThresh, -30.0f); at (0.2, PID::OutGlueRatio, 6.0f);
            at (2.2, PID::OutGlueOn, 0.0f);  at (3.3, PID::OutGlueOn, 1.0f);
            at (0.4, PID::OutDuck, 0.8f);    at (2.8, PID::OutDuck, 0.0f);   at (4.0, PID::OutDuck, 0.5f);
            at (0.8, PID::OutTilt, 6.0f);    at (3.1, PID::OutTilt, -4.0f);  at (4.4, PID::OutTilt, 0.0f);
            at (1.0, PID::OutHPF, 300.0f);   at (2.0, PID::OutHPF, 20.0f);
            at (1.1, PID::OutLPF, 2500.0f);  at (2.6, PID::OutLPF, 20000.0f);
            at (1.3, PID::OutWidth, 1.8f);   at (3.9, PID::OutWidth, 0.3f);
            at (1.5, PID::OutClipOn, 1.0f);  at (1.5, PID::OutClipDrive, 12.0f); at (3.7, PID::OutClipOn, 0.0f);
            at (1.7, PID::OutLimitOn, 0.0f); at (2.9, PID::OutLimitOn, 1.0f); at (2.9, PID::OutCeiling, -6.0f);
            at (1.9, PID::OutGain, 4.0f);    at (4.6, PID::OutGain, 0.0f);
            at (2.1, PID::OutMix, 0.8f);     at (4.8, PID::OutMix, 0.2f);
            at (5.0, PID::Bypass, 1.0f);     at (5.6, PID::Bypass, 0.0f);
            list.push_back (std::move (sc));
        }

        // 5) Chain automation: on/off, solo, parallel, mix, reorders that add
        //    and remove the Spectral latency.
        {
            Scenario sc;
            sc.name = "auto_chain";
            sc.setup = [] (AetherfallProcessor& p)
            {
                setChain (p, { ModuleType::Granular, ModuleType::TapeDelay, ModuleType::Filter, ModuleType::Saturator, ModuleType::Stereo });
                setParam (p, PID::OutMix, 0.8f);
            };
            auto at = [&sc] (double t, PID pid, float v)
            {
                sc.events.push_back ({ t, [pid, v] (AetherfallProcessor& p) { setParam (p, pid, v); } });
            };
            at (0.5, PID::TapeOn, 0.0f);     at (1.2, PID::TapeOn, 1.0f);
            at (0.8, PID::FiltParallel, 1.0f); at (2.2, PID::FiltParallel, 0.0f);
            at (1.0, PID::SatSolo, 1.0f);    at (1.6, PID::SatSolo, 0.0f);
            at (1.4, PID::GranMix, 0.3f);    at (3.0, PID::GranMix, 1.0f);
            sc.events.push_back ({ 2.0, [] (AetherfallProcessor& p)
                { setChain (p, { ModuleType::Spectral, ModuleType::Granular, ModuleType::TapeDelay, ModuleType::Filter }); } });
            sc.events.push_back ({ 3.5, [] (AetherfallProcessor& p)
                { setChain (p, { ModuleType::Stereo, ModuleType::Filter, ModuleType::Granular }); } });
            at (4.0, PID::StereoParallel, 1.0f);
            sc.events.push_back ({ 4.6, [] (AetherfallProcessor& p) { setChain (p, {}); } });
            list.push_back (std::move (sc));
        }

        // 6) MIDI + transport: tempo sync, retrigger, MIDI sources in the matrix.
        {
            Scenario sc;
            sc.name = "midi_transport";
            sc.transport = true;
            sc.setup = [] (AetherfallProcessor& p)
            {
                setChain (p, { ModuleType::Gate, ModuleType::TapeDelay, ModuleType::Drone, ModuleType::MultiTap, ModuleType::Comb });
                setParam (p, PID::TapeSync, 1.0f);
                setParam (p, PID::MtapSync, 1.0f);
                setParam (p, lfoParam (0, 2), 1.0f);        // LFO 1 synced
                setParam (p, lfoParam (0, 5), 2.0f);        // retrigger mode
                setParam (p, PID::CombTrack, 1.0f);
                const std::pair<ModSource, PID> routes[] = {
                    { ModSource::Lfo1, PID::CoreSize }, { ModSource::MidiNote, PID::DroneMix },
                    { ModSource::MidiVelocity, PID::TapeFeedback }, { ModSource::MidiModWheel, PID::CoreShimmer },
                    { ModSource::MidiPitchBend, PID::OutWidth }, { ModSource::Seq1, PID::MtapMix },
                    { ModSource::Chaos1, PID::CoreModDepth }, { ModSource::Env1, PID::GateMix },
                    { ModSource::AnalyzerPitch, PID::CombFreq } };
                int slot = 0;
                for (const auto& [src, dest] : routes)
                {
                    ModSlot s;
                    s.source = src;
                    s.dest = (std::int16_t) dest;
                    p.setModSlot (slot, s);
                    setParam (p, modAmountParam (slot), 0.4f);
                    ++slot;
                }
            };
            const int notes[] = { 57, 60, 64, 52, 45 };
            for (int k = 0; k < 5; ++k)
            {
                sc.midi.push_back ({ 0.05 + 1.2 * k, juce::MidiMessage::noteOn (1, notes[k], (juce::uint8) (60 + 12 * k)) });
                sc.midi.push_back ({ 0.9 + 1.2 * k, juce::MidiMessage::noteOff (1, notes[k]) });
                sc.midi.push_back ({ 0.4 + 1.2 * k, juce::MidiMessage::controllerEvent (1, 1, 20 * k) });
                sc.midi.push_back ({ 0.6 + 1.2 * k, juce::MidiMessage::pitchWheel (1, 2000 + 3000 * k) });
            }
            list.push_back (std::move (sc));
        }

        // 7) Heavy chain at other rates / block sizes / quality modes.
        {
            Scenario sc;
            sc.name = "heavy_44k1_irregular_blocks";
            sc.sampleRate = 44100.0;
            sc.blocks = { 37, 512, 64, 1, 300, 128, 1024, 5 };
            sc.setup = [] (AetherfallProcessor& p) { setHeavyChain (p); setParam (p, PID::CoreShimmer, 0.4f); };
            list.push_back (std::move (sc));
        }
        {
            Scenario sc;
            sc.name = "heavy_96k";
            sc.sampleRate = 96000.0;
            sc.blocks = { 256 };
            sc.setup = [] (AetherfallProcessor& p) { setHeavyChain (p); setParam (p, PID::SatOversample, 2.0f); };
            list.push_back (std::move (sc));
        }
        for (int q = 0; q < 3; ++q)
        {
            Scenario sc;
            sc.name = "heavy_quality" + std::to_string (q);
            sc.setup = [q] (AetherfallProcessor& p)
            {
                setHeavyChain (p);
                setParam (p, PID::GlobQuality, (float) q);
                setParam (p, PID::CoreShimmer, 0.4f);
                setParam (p, PID::SatOversample, 1.0f);
            };
            list.push_back (std::move (sc));
        }
        {
            Scenario sc;
            sc.name = "typical_chain_bench";
            sc.setup = [] (AetherfallProcessor& p)
            {
                setChain (p, { ModuleType::Granular, ModuleType::TapeDelay, ModuleType::Filter, ModuleType::Saturator, ModuleType::Stereo });
                setParam (p, PID::CoreShimmer, 0.4f);
            };
            list.push_back (std::move (sc));
        }
        {
            Scenario sc;
            sc.name = "core_only_default";
            list.push_back (std::move (sc));
        }

        return list;
    }

    std::string envOr (const char* name, const char* fallback)
    {
        const char* v = std::getenv (name);
        return v != nullptr ? std::string (v) : std::string (fallback);
    }

    bool writeFile (const juce::File& f, const std::vector<float>& data)
    {
        f.deleteFile();
        juce::FileOutputStream os (f);
        return os.openedOk() && os.write (data.data(), data.size() * sizeof (float));
    }

    bool readFile (const juce::File& f, std::vector<float>& data)
    {
        juce::MemoryBlock mb;
        if (! f.loadFileAsData (mb))
            return false;
        data.resize (mb.getSize() / sizeof (float));
        std::memcpy (data.data(), mb.getData(), data.size() * sizeof (float));
        return true;
    }
}

TEST_CASE ("Null-test harness (record / compare against a reference build)", "[.null]")
{
    const auto dirName = envOr ("AETHERFALL_NULL_DIR", "");
    const auto mode = envOr ("AETHERFALL_NULL_MODE", "compare");
    const auto filter = envOr ("AETHERFALL_NULL_FILTER", "");
    const int reps = std::max (1, std::atoi (envOr ("AETHERFALL_NULL_REPS", "1").c_str()));

    if (dirName.empty())
    {
        WARN ("Set AETHERFALL_NULL_DIR (and AETHERFALL_NULL_MODE=record|compare) to run the null test.");
        return;
    }

    const juce::File dir (dirName);
    dir.createDirectory();
    const bool record = mode == "record";

    double totalTime = 0.0, totalAudio = 0.0, worstDb = -1000.0;
    int failures = 0, count = 0, bitExact = 0;

    std::printf ("\n%-44s %9s %8s %12s %10s\n", "scenario", "time ms", "%core", "residual dB", "diff smp");

    for (const auto& sc : buildScenarios())
    {
        if (! filter.empty() && sc.name.find (filter) == std::string::npos)
            continue;

        double best = 1.0e9;
        std::vector<float> out;
        for (int r = 0; r < reps; ++r)
        {
            double secs = 0.0;
            auto o = render (sc, secs);
            best = std::min (best, secs);
            if (r == 0)
                out = std::move (o);
        }

        const double audioSecs = (double) out.size() / 2.0 / sc.sampleRate;
        totalTime += best;
        totalAudio += audioSecs;
        ++count;

        const auto file = dir.getChildFile (sc.name + ".f32");
        double residualDb = -1000.0;
        long long diffSamples = 0;

        if (record)
        {
            double unused = 0.0;
            const auto again = render (sc, unused);
            INFO ("scenario " << sc.name << " is not deterministic");
            CHECK (again == out);
            REQUIRE (writeFile (file, out));
        }
        else
        {
            std::vector<float> ref;
            INFO ("missing reference for " << sc.name << " (record it first)");
            REQUIRE (readFile (file, ref));
            REQUIRE (ref.size() == out.size());

            double maxDiff = 0.0;
            for (size_t i = 0; i < out.size(); ++i)
            {
                const double d = std::abs ((double) out[i] - (double) ref[i]);
                if (d > 0.0 || ! std::isfinite (d))
                {
                    ++diffSamples;
                    maxDiff = std::isfinite (d) ? std::max (maxDiff, d) : 1.0e9;
                }
            }
            residualDb = maxDiff > 0.0 ? 20.0 * std::log10 (maxDiff) : -1000.0;
            worstDb = std::max (worstDb, residualDb);
            if (diffSamples == 0)
                ++bitExact;

            if (residualDb > nullThresholdDb)
                ++failures;
            INFO ("scenario " << sc.name << " residual " << residualDb << " dBFS");
            CHECK (residualDb <= nullThresholdDb);
        }

        std::printf ("%-44s %9.2f %8.3f %12s %10lld\n", sc.name.c_str(), best * 1000.0, 100.0 * best / audioSecs,
                     record ? "(recorded)" : (residualDb <= -999.0 ? "bit-exact" : std::to_string (residualDb).c_str()),
                     diffSamples);
        std::fflush (stdout);
    }

    std::printf ("\nTOTAL: %d scenarios, %.1f s of audio in %.3f s (%.3f %% of one core)\n",
                 count, totalAudio, totalTime, 100.0 * totalTime / std::max (1.0e-9, totalAudio));
    if (! record)
        std::printf ("bit-exact: %d / %d, worst residual: %s dBFS, failures (> %.0f dBFS): %d\n",
                     bitExact, count, worstDb <= -999.0 ? "-inf" : std::to_string (worstDb).c_str(),
                     nullThresholdDb, failures);
    std::fflush (stdout);
}
