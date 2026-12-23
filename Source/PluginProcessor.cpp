#include "PluginProcessor.h"
#include "PluginEditor.h"

using namespace posy;

namespace
{
constexpr int kMaxTake = 64;
const juce::Identifier kTakeTag { "Take" };
const juce::Identifier kChordTag { "Chord" };
const juce::Identifier kBankTag { "CustomBank" };

ChordDef toDef (const CustomChord& c)
{
    ChordDef d { nullptr, 0, {} };
    for (int n : c.notes)
        if (d.count < kMaxStored)
            d.notes[d.count++] = n;
    return d;
}
} // namespace

PosyProcessor::PosyProcessor()
    // An instrument with an always-silent audio output: Live loads VST3 MIDI
    // generators as instruments, and hosts expect instruments to have one.
    : AudioProcessor (BusesProperties().withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "PosyState", createParameterLayout())
{
    for (auto* p : getParameters())
        if (auto* withId = dynamic_cast<juce::AudioProcessorParameterWithID*> (p))
            params[withId->paramID] = apvts.getRawParameterValue (withId->paramID);

    for (auto& n : uiNotes) n.store (0);
    apvts.addParameterListener (ids::chordSet, this);
    events.reserve (1024);
    notesOut.reserve (4096);
    startTimerHz (20);
}

PosyProcessor::~PosyProcessor()
{
    stopTimer();
    apvts.removeParameterListener (ids::chordSet, this);
}

// Choosing a factory set (from the panel, the host or automation) leaves any
// custom bank. Called on whichever thread changed the parameter.
void PosyProcessor::parameterChanged (const juce::String&, float)
{
    customActive.store (false);
    editMode.store (false);
}

void PosyProcessor::loadSet (int index)
{
    customActive.store (false);
    editMode.store (false);
    setParam (ids::chordSet, (float) (juce::jlimit (0, numChordSets() - 1, index) + 1));
    ++bankVersion;
}

bool PosyProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto out = layouts.getMainOutputChannelSet();
    return out == juce::AudioChannelSet::stereo() || out == juce::AudioChannelSet::mono();
}

void PosyProcessor::prepareToPlay (double, int)
{
    passthrough.ensureSize (4096);
}

PlayerSettings PosyProcessor::readSettings() const
{
    auto geti = [this] (const char* id) { return juce::roundToInt (getParam (id)); };
    auto getb = [this] (const char* id) { return getParam (id) > 0.5f; };

    PlayerSettings s;
    s.setIndex        = geti (ids::chordSet) - 1;
    s.voice.transpose = geti (ids::key);
    s.voice.octave    = geti (ids::octave);
    s.voice.invert    = geti (ids::invert);
    s.voice.spread    = (Spread) juce::jlimit (0, 2, geti (ids::spread));
    s.voice.bass      = getb (ids::bass);
    s.strumMs         = geti (ids::strum);
    s.strumDown       = getb (ids::strumDown);
    s.velocity        = geti (ids::velocity);
    s.fixedVelocity   = getb (ids::fixedVel);
    s.legato          = getb (ids::legato);
    s.followOctave    = getb (ids::followOct);
    s.hold            = getb (ids::hold);
    s.arp             = getb (ids::arp);
    s.arpMode         = (ArpMode) juce::jlimit (0, kNumArpModes - 1, geti (ids::arpMode));
    s.arpRate         = juce::jlimit (0, kNumArpRates - 1, geti (ids::arpRate));
    s.arpOctaves      = geti (ids::arpOct);
    s.arpGate         = geti (ids::arpGate);
    return s;
}

Voicing PosyProcessor::previewVoicing (int key) const
{
    const auto s = readSettings();
    key = juce::jlimit (0, kKeys - 1, key);
    if (customActive.load())
        return voice (toDef (custom.chords[(size_t) key]), s.voice);
    return voice (chordSet (s.setIndex).chords[key], s.voice);
}

juce::String PosyProcessor::chordName (int key) const
{
    key = juce::jlimit (0, kKeys - 1, key);
    if (customActive.load())
        return custom.chords[(size_t) key].name;
    return chordSet (setIndex()).chords[key].name;
}

juce::String PosyProcessor::setTitle() const
{
    if (customActive.load())
        return custom.name + (customDirty ? " *" : "");
    return chordSet (setIndex()).genre;
}

// ---------------------------------------------------------------------------
void PosyProcessor::processBlock (juce::AudioBuffer<float>& audio, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;
    const int numSamples = audio.getNumSamples();
    audio.clear();   // MIDI only

    if (panicRequested.exchange (false))
        player.panic();

    // --- keys: the panel's pads first, then the incoming MIDI ----------------
    events.clear();
    {
        const auto scope = padFifo.read (padFifo.getNumReady());
        for (int i = 0; i < scope.blockSize1; ++i) events.push_back (padEvents[(size_t) (scope.startIndex1 + i)]);
        for (int i = 0; i < scope.blockSize2; ++i) events.push_back (padEvents[(size_t) (scope.startIndex2 + i)]);
    }

    // Notes are taken over: each key of the keyboard picks a chord of the set,
    // and its octave moves the chord (KEYBOARD OCTAVE). Everything else -- mod
    // wheel, pitch bend, sustain -- passes straight through to the instrument.
    //
    // In EDIT mode notes pass straight through too, so you hear the voicing
    // you're playing, and the chord is caught when you let go of it.
    const int channel = juce::jlimit (1, 16, juce::roundToInt (getParam (ids::channel)));
    const bool capturing = editMode.load();
    passthrough.clear();
    for (const auto meta : midi)
    {
        const auto msg = meta.getMessage();
        const int pos = juce::jlimit (0, juce::jmax (0, numSamples - 1), meta.samplePosition);
        // A key that went down before EDIT was switched on still releases its
        // chord; one that went down during EDIT still passes its note-off on.
        const bool thru = msg.isNoteOnOrOff()
                       && (heldIn.test ((size_t) msg.getNoteNumber()) || (capturing && msg.isNoteOn()));
        if (thru)
        {
            const int n = msg.getNoteNumber();
            auto thru = msg;
            thru.setChannel (channel);
            passthrough.addEvent (thru, pos);
            sounding[(size_t) n] = msg.isNoteOn();
            if (msg.isNoteOn())
            {
                heldIn.set ((size_t) n);
                if (heldIn.count() >= peakIn.count())
                    peakIn = heldIn;
            }
            else
            {
                heldIn.reset ((size_t) n);
                if (heldIn.none() && peakIn.any())
                {
                    if (capturing)
                    {
                        const auto scope = captureFifo.write (1);
                        if (scope.blockSize1 > 0)
                            captures[(size_t) scope.startIndex1] = peakIn;
                    }
                    peakIn.reset();
                }
            }
        }
        else if (msg.isNoteOnOrOff())
        {
            const int n = msg.getNoteNumber();
            KeyEvent e;
            e.offset   = pos;
            e.on       = msg.isNoteOn();
            e.source   = n;
            e.key      = n % 12;
            e.octave   = n / 12 - 5;         // MIDI 60 (C3 in Live) is the home octave
            e.velocity = msg.getVelocity();
            events.push_back (e);
        }
        else if (msg.isAllNotesOff() || msg.isAllSoundOff())
        {
            player.panic();
            passthrough.addEvent (msg, pos);
        }
        else
        {
            passthrough.addEvent (msg, pos);
        }
    }
    std::stable_sort (events.begin(), events.end(),
                      [] (const KeyEvent& a, const KeyEvent& b) { return a.offset < b.offset; });

    // --- transport -------------------------------------------------------------
    BlockInfo info;
    info.numSamples = numSamples;
    info.sampleRate = getSampleRate() > 0.0 ? getSampleRate() : 44100.0;
    if (auto* ph = getPlayHead())
        if (auto pos = ph->getPosition())
        {
            info.playing = pos->getIsPlaying();
            info.bpm     = pos->getBpm().orFallback (120.0);
            info.ppq     = pos->getPpqPosition().orFallback (0.0);
        }

    // --- play --------------------------------------------------------------------
    notesOut.clear();
    auto settings = readSettings();
    if (customActive.load())
        settings.chords = beginReadBank();
    player.process (info, settings, events.data(), (int) events.size(), notesOut);

    midi.clear();
    midi.addEvents (passthrough, 0, numSamples, 0);

    // Dragging on a held pad: notes it starts take the new velocity (inside the
    // player), and the drag goes out as pressure or a CC so a sounding chord
    // can swell and fade too. Letting go of the pad puts the controller back.
    const int dragMode = juce::jlimit (0, 3, juce::roundToInt (getParam (ids::dragSends)));
    for (const auto& e : events)
    {
        if (e.source < kPadSource)
            continue;
        if (e.velocityOnly && dragMode != 3)
        {
            const int v = e.velocity;
            midi.addEvent (dragMode == 0 ? juce::MidiMessage::channelPressureChange (channel, v)
                                         : juce::MidiMessage::controllerEvent (channel, dragMode == 1 ? 1 : 11, v),
                           e.offset);
            dragSentMode = dragMode;
        }
        else if (! e.on && dragSentMode >= 0)
        {
            midi.addEvent (dragSentMode == 0 ? juce::MidiMessage::channelPressureChange (channel, 0)
                         : dragSentMode == 1 ? juce::MidiMessage::controllerEvent (channel, 1, 0)
                                             : juce::MidiMessage::controllerEvent (channel, 11, 127),
                           e.offset);
            dragSentMode = -1;
        }
    }
    for (const auto& n : notesOut)
    {
        if (n.on)
            midi.addEvent (juce::MidiMessage::noteOn (channel, n.note, (juce::uint8) n.velocity), n.offset);
        else
            midi.addEvent (juce::MidiMessage::noteOff (channel, n.note), n.offset);
        sounding[(size_t) n.note] = n.on;
    }

    // --- panel state ---------------------------------------------------------------
    std::array<uint32_t, 4> bits {};
    for (int i = 0; i < 128; ++i)
        if (sounding[(size_t) i])
            bits[(size_t) (i >> 5)] |= 1u << (i & 31);
    for (size_t i = 0; i < 4; ++i)
        uiNotes[i].store (bits[i], std::memory_order_relaxed);

    uint32_t down = 0;
    for (int k = 0; k < kKeys; ++k)
        if (player.keyIsDown (k))
            down |= 1u << k;
    uiKeysDown.store (down, std::memory_order_relaxed);
    uiKey.store (player.currentKey(), std::memory_order_relaxed);
    uiPlaying.store (info.playing, std::memory_order_relaxed);

    const auto& st = player.started();
    if (st.serial != lastSerial)
    {
        lastSerial = st.serial;
        const auto scope = startedFifo.write (1);
        if (scope.blockSize1 > 0)
            startedEvents[(size_t) scope.startIndex1] = st;
    }
}

// ---------------------------------------------------------------------------
// Panel
// ---------------------------------------------------------------------------
void PosyProcessor::pressPad (int key, int velocity)
{
    const juce::SpinLock::ScopedLockType lock (padWriteLock);
    const auto scope = padFifo.write (1);
    if (scope.blockSize1 > 0)
    {
        KeyEvent e;
        e.on = true; e.source = kPadSource + key; e.key = key; e.octave = 0;
        e.velocity = juce::jlimit (1, 127, velocity);
        padEvents[(size_t) scope.startIndex1] = e;
    }
}

void PosyProcessor::padVelocity (int key, int velocity)
{
    const juce::SpinLock::ScopedLockType lock (padWriteLock);
    const auto scope = padFifo.write (1);
    if (scope.blockSize1 > 0)
    {
        KeyEvent e;
        e.on = true; e.velocityOnly = true; e.source = kPadSource + key; e.key = key;
        e.velocity = juce::jlimit (1, 127, velocity);
        padEvents[(size_t) scope.startIndex1] = e;
    }
}

void PosyProcessor::releasePad (int key)
{
    const juce::SpinLock::ScopedLockType lock (padWriteLock);
    const auto scope = padFifo.write (1);
    if (scope.blockSize1 > 0)
    {
        KeyEvent e;
        e.on = false; e.source = kPadSource + key; e.key = key;
        padEvents[(size_t) scope.startIndex1] = e;
    }
}

void PosyProcessor::setParam (const juce::String& id, float plainValue)
{
    if (auto* p = apvts.getParameter (id))
    {
        p->beginChangeGesture();
        p->setValueNotifyingHost (p->convertTo0to1 (plainValue));
        p->endChangeGesture();
    }
}

// ---------------------------------------------------------------------------
// Take
// ---------------------------------------------------------------------------
void PosyProcessor::timerCallback()
{
    const auto scope = startedFifo.read (startedFifo.getNumReady());
    auto take = [this] (const Started& st)
    {
        if (! recordTake || st.key < 0 || st.voicing.count == 0)
            return;
        TakeChord c;
        c.setNumber = st.setIndex + 1;
        c.key = st.key;
        // The name as the pad showed it: the stored name moved by KEY, the
        // same as the notes are.
        c.name = posy::ui::transposeChordName (chordName (st.key), st.transpose);
        for (int i = 0; i < st.voicing.count; ++i)
            c.notes.add (st.voicing.notes[(size_t) i]);

        // The same chord again straight away (a restrike, a held repeat) is
        // one chord in the take.
        if (! takeChords.isEmpty() && takeChords.getLast().notes == c.notes)
            return;
        takeChords.add (c);
        while (takeChords.size() > kMaxTake)
            takeChords.remove (0);
        ++takeVersion;
    };
    for (int i = 0; i < scope.blockSize1; ++i) take (startedEvents[(size_t) (scope.startIndex1 + i)]);
    for (int i = 0; i < scope.blockSize2; ++i) take (startedEvents[(size_t) (scope.startIndex2 + i)]);

    // Chords played in while editing: onto the selected pad, then the next.
    const auto caught = captureFifo.read (captureFifo.getNumReady());
    auto land = [this] (const std::bitset<128>& b)
    {
        if (! editMode.load())
            return;
        juce::Array<int> notes;
        for (int n = 0; n < 128; ++n)
            if (b.test ((size_t) n))
                notes.add (n);
        const int pad = selectedPad;
        setPadNotes (pad, notes);
        captureText = juce::String (keyName (pad)) + juce::String::fromUTF8 (" \xe2\x86\x90 ")
                    + custom.chords[(size_t) pad].name;
        selectedPad = (pad + 1) % kKeys;
        ++bankVersion;
    };
    for (int i = 0; i < caught.blockSize1; ++i) land (captures[(size_t) (caught.startIndex1 + i)]);
    for (int i = 0; i < caught.blockSize2; ++i) land (captures[(size_t) (caught.startIndex2 + i)]);
}

// ---------------------------------------------------------------------------
// Custom banks
// ---------------------------------------------------------------------------
void PosyProcessor::publishBank()
{
    const int pub = bankPublished.load (std::memory_order_acquire);
    const int read = bankReading.load (std::memory_order_acquire);
    int slot = 0;
    while (slot == pub || slot == read)
        ++slot;
    auto& table = bankTables[(size_t) slot];
    for (int k = 0; k < kKeys; ++k)
        table[(size_t) k] = toDef (custom.chords[(size_t) k]);
    bankPublished.store (slot, std::memory_order_release);
}

void PosyProcessor::bankEdited()
{
    customDirty = true;
    publishBank();
    ++bankVersion;
}

void PosyProcessor::startEditing()
{
    if (customActive.load())
        return;
    const auto& set = chordSet (setIndex());
    custom = {};
    custom.name = "From " + juce::String (set.number).paddedLeft ('0', 3) + " " + set.genre;
    for (int k = 0; k < kKeys; ++k)
    {
        auto& c = custom.chords[(size_t) k];
        c.name = set.chords[k].name;
        c.named = true;                      // keep the original names unless the notes change
        for (int i = 0; i < set.chords[k].count; ++i)
            c.notes.addIfNotAlreadyThere (set.chords[k].notes[i]);
        c.notes.sort();
    }
    publishBank();
    customActive.store (true);
    customDirty = true;
    ++bankVersion;
}

void PosyProcessor::newBank()
{
    custom = {};
    custom.name = "New Bank";
    publishBank();
    customActive.store (true);
    customDirty = false;
    selectedPad = 0;
    editMode.store (true);
    ++bankVersion;
}

bool PosyProcessor::loadBank (const juce::File& f)
{
    CustomBank b;
    if (! banks::load (f, b))
        return false;
    custom = b;
    publishBank();
    customActive.store (true);
    customDirty = false;
    ++bankVersion;
    return true;
}

bool PosyProcessor::saveBank()
{
    if (! customActive.load() || custom.file == juce::File())
        return false;
    if (! banks::save (custom, custom.file))
        return false;
    customDirty = false;
    ++bankVersion;
    ++bankFilesVersion;
    return true;
}

bool PosyProcessor::saveBankAs (const juce::String& rawName)
{
    const auto name = banks::sanitise (rawName);
    if (name.isEmpty() || ! customActive.load())
        return false;
    const auto f = banks::fileFor (name);
    auto copy = custom;
    copy.name = name;
    if (! banks::save (copy, f))
        return false;
    custom.name = name;
    custom.file = f;
    customDirty = false;
    ++bankVersion;
    ++bankFilesVersion;
    return true;
}

void PosyProcessor::bankFileRenamed (const juce::File& from, const juce::File& to, const juce::String& name)
{
    if (customActive.load() && custom.file == from)
    {
        custom.file = to;
        custom.name = name;
        ++bankVersion;
    }
    ++bankFilesVersion;
}

void PosyProcessor::setPadNotes (int key, juce::Array<int> notes)
{
    startEditing();
    key = juce::jlimit (0, kKeys - 1, key);
    notes.sort();
    juce::Array<int> unique;
    for (int n : notes)
        if (juce::isPositiveAndBelow (n, 128) && unique.size() < kMaxStored)
            unique.addIfNotAlreadyThere (n);
    auto& c = custom.chords[(size_t) key];
    c.notes = unique;
    c.name = juce::String (nameChord (unique.getRawDataPointer(), unique.size()));
    c.named = false;
    bankEdited();
}

void PosyProcessor::setPadName (int key, const juce::String& name)
{
    startEditing();
    auto& c = custom.chords[(size_t) juce::jlimit (0, kKeys - 1, key)];
    c.named = name.trim().isNotEmpty();
    c.name = c.named ? name.trim().substring (0, 24)
                     : juce::String (nameChord (c.notes.getRawDataPointer(), c.notes.size()));
    bankEdited();
}

void PosyProcessor::clearPad (int key)
{
    startEditing();
    auto& c = custom.chords[(size_t) juce::jlimit (0, kKeys - 1, key)];
    c.notes.clear();
    c.name.clear();
    c.named = false;
    bankEdited();
}

void PosyProcessor::togglePadNote (int key, int note)
{
    startEditing();
    key = juce::jlimit (0, kKeys - 1, key);
    auto& c = custom.chords[(size_t) key];
    if (c.notes.contains (note))
        c.notes.removeFirstMatchingValue (note);
    else if (c.notes.size() < kMaxStored)
        c.notes.addUsingDefaultSort (note);
    if (! c.named)
        c.name = juce::String (nameChord (c.notes.getRawDataPointer(), c.notes.size()));
    bankEdited();
}

void PosyProcessor::setEditing (bool on)
{
    if (on)
    {
        startEditing();
        if (playingKey() >= 0)
            selectedPad = playingKey();
        captureText.clear();
    }
    editMode.store (on);
    ++bankVersion;
}

juce::File PosyProcessor::writeTakeMidi() const
{
    constexpr int ppq = 960;
    juce::MidiMessageSequence seq;
    seq.addEvent (juce::MidiMessage::textMetaEvent (3, "Posy take"), 0.0);
    double t = 0.0;
    const double len = (double) beatsPerTakeChord * ppq;
    const int velocity = juce::roundToInt (getParam (ids::velocity));
    for (const auto& c : takeChords)
    {
        for (int n : c.notes)
        {
            seq.addEvent (juce::MidiMessage::noteOn (1, n, (juce::uint8) velocity), t);
            seq.addEvent (juce::MidiMessage::noteOff (1, n), t + len - 1.0);
        }
        t += len;
    }
    seq.updateMatchedPairs();

    juce::MidiFile file;
    file.setTicksPerQuarterNote (ppq);
    file.addTrack (seq);

    auto dir = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("Posy");
    dir.createDirectory();
    const auto first = takeChords.isEmpty() ? juce::String ("Empty") : takeChords.getFirst().name;
    auto out = dir.getChildFile (juce::File::createLegalFileName (
        "Posy " + juce::String (takeChords.size()) + " chords from " + first + ".mid"));
    out.deleteFile();
    if (auto stream = out.createOutputStream())
        file.writeTo (*stream);
    return out;
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
void PosyProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    auto state = apvts.copyState();
    for (int i = state.getNumChildren(); --i >= 0;)
        if (state.getChild (i).hasType (kTakeTag))
            state.removeChild (i, nullptr);

    juce::ValueTree take (kTakeTag);
    take.setProperty ("record", recordTake, nullptr);
    take.setProperty ("beats", beatsPerTakeChord, nullptr);
    for (const auto& c : takeChords)
    {
        juce::StringArray notes;
        for (int n : c.notes) notes.add (juce::String (n));
        juce::ValueTree t (kChordTag);
        t.setProperty ("set", c.setNumber, nullptr);
        t.setProperty ("key", c.key, nullptr);
        t.setProperty ("name", c.name, nullptr);
        t.setProperty ("notes", notes.joinIntoString (","), nullptr);
        take.appendChild (t, nullptr);
    }
    state.appendChild (take, nullptr);

    for (int i = state.getNumChildren(); --i >= 0;)
        if (state.getChild (i).hasType (kBankTag))
            state.removeChild (i, nullptr);
    if (customActive.load())
    {
        juce::ValueTree bank (kBankTag);
        bank.setProperty ("file", custom.file.getFullPathName(), nullptr);
        bank.setProperty ("dirty", customDirty, nullptr);
        bank.appendChild (custom.toTree(), nullptr);
        state.appendChild (bank, nullptr);
    }
    state.setProperty ("stateVersion", 2, nullptr);

    if (auto xml = state.createXml())
        copyXmlToBinary (*xml, destData);
}

void PosyProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    auto xml = getXmlFromBinary (data, sizeInBytes);
    if (xml == nullptr)
        return;
    auto state = juce::ValueTree::fromXml (*xml);
    if (! state.hasType (apvts.state.getType()))
        return;

    takeChords.clear();
    if (auto take = state.getChildWithName (kTakeTag); take.isValid())
    {
        recordTake = (bool) take.getProperty ("record", true);
        beatsPerTakeChord = juce::jlimit (1, 16, (int) take.getProperty ("beats", 4));
        for (auto t : take)
        {
            TakeChord c;
            c.setNumber = t["set"];
            c.key = t["key"];
            c.name = t["name"].toString();
            for (auto& s : juce::StringArray::fromTokens (t["notes"].toString(), ",", {}))
                c.notes.add (juce::jlimit (0, 127, s.getIntValue()));
            if (! c.notes.isEmpty())
                takeChords.add (c);
        }
        state.removeChild (take, nullptr);
    }
    ++takeVersion;

    // A custom bank in use when the set was saved comes back with it, whether
    // or not its file still exists.
    auto bank = state.getChildWithName (kBankTag);
    if (bank.isValid())
        state.removeChild (bank, nullptr);
    apvts.replaceState (state);   // (this clears customActive via the chordSet listener)

    editMode.store (false);
    if (bank.isValid())
    {
        custom = CustomBank::fromTree (bank.getChildWithName (banks::tag));
        const auto path = bank["file"].toString();
        custom.file = juce::File::isAbsolutePath (path) ? juce::File (path) : juce::File();
        customDirty = (bool) bank["dirty"];
        publishBank();
        customActive.store (true);
    }
    ++bankVersion;
}

juce::AudioProcessorEditor* PosyProcessor::createEditor()
{
    return new PosyEditor (*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new PosyProcessor();
}
