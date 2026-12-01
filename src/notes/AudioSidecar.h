#pragma once
// =====================================================================================
//  AudioSidecar: saves the note editor's captured audio (AudioStore) next to the DAW project
//  state instead of inside it (JUCE; message or background thread, never the audio thread).
//
//  Files (folder = <user application data>/PolyTune/Audio by default):
//    <id>.flac   mono, 16 bit, the stored seconds one after another (lossless: the AudioStore
//                holds 16-bit samples, so a save / load round trip is bit exact)
//    <id>.json   { "version": 1, "rate": 48000, "seconds": [ 0, 1, 2, 7, ... ] } = the timeline
//                second each block of `rate` samples in the FLAC belongs to
//  <id> is a fresh UUID for every save that has new audio; a file is never rewritten, so two
//  plugin instances that loaded the same state (a duplicated track) can never overwrite each
//  other's audio (copy-on-write: the first one to save new audio writes a new id).
// =====================================================================================
#include <juce_audio_formats/juce_audio_formats.h>
#include "AudioStore.h"

#include <atomic>
#include <vector>

namespace polytune::notes {

struct AudioSidecar
{
    static juce::File defaultFolder()
    {
        return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory).getChildFile ("PolyTune").getChildFile ("Audio");
    }
    static juce::File flacFile (const juce::File& folder, const juce::String& id) { return folder.getChildFile (id + ".flac"); }
    static juce::File indexFile (const juce::File& folder, const juce::String& id) { return folder.getChildFile (id + ".json"); }

    static bool exists (const juce::File& folder, const juce::String& id)
    {
        return id.isNotEmpty() && flacFile (folder, id).existsAsFile() && indexFile (folder, id).existsAsFile();
    }

    static void remove (const juce::File& folder, const juce::String& id)
    {
        if (id.isEmpty()) return;
        flacFile (folder, id).deleteFile();
        indexFile (folder, id).deleteFile();
    }

    // Writes every stored second of `store`. False (and nothing left behind) on failure or if
    // nothing is stored.
    static bool save (const AudioStore& store, const juce::File& folder, const juce::String& id)
    {
        const int rate = store.sampleRate();
        const std::vector<int> secs = store.writtenSeconds();
        if (rate <= 0 || secs.empty() || id.isEmpty()) return false;
        if (! folder.createDirectory()) return false;
        const juce::File f = flacFile (folder, id), tmp = f.getSiblingFile (id + ".flac.part");
        tmp.deleteFile();
        bool ok = false;
        {
            juce::FlacAudioFormat flac;
            std::unique_ptr<juce::OutputStream> os (tmp.createOutputStream().release());
            if (os == nullptr) return false;
            std::unique_ptr<juce::AudioFormatWriter> w (flac.createWriterFor (os.get(), (double) rate, 1, 16, {}, 3));
            if (w == nullptr) return false;
            os.release();   // the writer owns it now
            std::vector<int16_t> sec ((size_t) rate);
            std::vector<int> ints ((size_t) rate);
            ok = true;
            for (int s : secs)
            {
                if (! store.readSecond (s, sec.data())) std::fill (sec.begin(), sec.end(), (int16_t) 0);
                for (int i = 0; i < rate; ++i) ints[(size_t) i] = (int) sec[(size_t) i] * 65536;   // left-justified 32-bit
                const int* chans[] = { ints.data(), nullptr };
                if (! w->write (chans, rate)) { ok = false; break; }
            }
        }
        if (ok)
        {
            auto* o = new juce::DynamicObject();
            o->setProperty ("version", 1);
            o->setProperty ("rate", rate);
            juce::Array<juce::var> arr;
            for (int s : secs) arr.add (s);
            o->setProperty ("seconds", arr);
            ok = indexFile (folder, id).replaceWithText (juce::JSON::toString (juce::var (o), true)) && tmp.moveFileTo (f);
        }
        if (! ok) { tmp.deleteFile(); remove (folder, id); }
        return ok;
    }

    struct Loaded
    {
        int rate = 0;
        std::vector<int> seconds;
        std::vector<int16_t> samples;   // seconds.size() * rate
        bool empty() const { return rate <= 0 || seconds.empty(); }
    };

    // Reads a saved sidecar. False if missing or inconsistent. `cancel` may abort it.
    static bool load (const juce::File& folder, const juce::String& id, Loaded& out, const std::atomic<bool>* cancel = nullptr)
    {
        out = {};
        if (! exists (folder, id)) return false;
        const juce::var idx = juce::JSON::parse (indexFile (folder, id));
        const int rate = (int) idx.getProperty ("rate", 0);
        const juce::var secs = idx.getProperty ("seconds", juce::var());
        const juce::Array<juce::var>* arr = secs.getArray();
        if (rate <= 0 || rate > 768000 || arr == nullptr) return false;
        for (const auto& v : *arr)
        {
            const int s = (int) v;
            if (s < 0 || s >= AudioStore::kMaxSeconds || (! out.seconds.empty() && s <= out.seconds.back())) return false;
            out.seconds.push_back (s);
        }
        juce::FlacAudioFormat flac;
        std::unique_ptr<juce::AudioFormatReader> r (flac.createReaderFor (flacFile (folder, id).createInputStream().release(), true));
        if (r == nullptr || (int) std::lround (r->sampleRate) != rate || r->numChannels < 1
            || r->lengthInSamples != (juce::int64) out.seconds.size() * rate) return false;
        out.rate = rate;
        out.samples.resize (out.seconds.size() * (size_t) rate);
        std::vector<int> ints ((size_t) rate);
        for (size_t k = 0; k < out.seconds.size(); ++k)
        {
            if (cancel != nullptr && cancel->load()) return false;
            int* dst[] = { ints.data(), nullptr };
            if (! r->read (dst, 1, (juce::int64) k * rate, rate, false)) return false;
            for (int i = 0; i < rate; ++i) out.samples[k * (size_t) rate + (size_t) i] = (int16_t) (ints[(size_t) i] >> 16);
        }
        return true;
    }

    // Puts loaded audio into the store (resampled when the store runs at another rate). The store's
    // sample rate must be set.
    static bool apply (AudioStore& store, const Loaded& l)
    {
        const int sr = store.sampleRate();
        if (sr <= 0 || l.empty()) return false;
        std::vector<float> run, res;
        size_t k = 0;
        while (k < l.seconds.size())
        {
            size_t e = k + 1;
            while (e < l.seconds.size() && l.seconds[e] == l.seconds[e - 1] + 1) ++e;   // contiguous seconds
            run.resize ((e - k) * (size_t) l.rate);
            for (size_t i = 0; i < run.size(); ++i) run[i] = (float) l.samples[k * (size_t) l.rate + i] * (1.0f / 32767.0f);
            const double t0 = (double) l.seconds[k];
            if (sr == l.rate) store.writeOffline (t0, run.data(), (int) run.size());
            else
            {
                const double ratio = (double) l.rate / (double) sr;
                res.assign ((size_t) ((double) run.size() / ratio), 0.0f);
                juce::LagrangeInterpolator li;
                li.process (ratio, run.data(), res.data(), (int) res.size(), (int) run.size(), 0);
                store.writeOffline (t0, res.data(), (int) res.size());
            }
            k = e;
        }
        return true;
    }
};

} // namespace polytune::notes
