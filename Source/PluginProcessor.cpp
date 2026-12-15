#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "Diagnostics.h"

namespace altra
{

namespace
{
    constexpr auto stateTag       = "AltraPlugHost";
    constexpr auto hostedStateTag = "HostedState";
    constexpr auto windowTag      = "Window";

    std::atomic<int> liveInstances { 0 };

    // Our buses. Fixed: hosts read them when the device is inserted, and saved routings refer
    // to them, so don't change them lightly.
    constexpr int numOutputPairs = 16;
    constexpr int sidechainBus = ALTRA_IS_INSTRUMENT ? 0 : 1; // input bus index

    bool isMonoOrStereo (const juce::AudioChannelSet& set)
    {
        return set == juce::AudioChannelSet::mono() || set == juce::AudioChannelSet::stereo();
    }

    /** Copies one bus into another: mono is spread to both sides, stereo into mono is averaged,
        and destination channels with no source are cleared. */
    void copyBus (const juce::AudioBuffer<float>& source, juce::AudioBuffer<float>& dest)
    {
        const auto numSamples = dest.getNumSamples();
        const auto sourceChannels = source.getNumChannels();
        const auto destChannels = dest.getNumChannels();

        if (destChannels == 1 && sourceChannels >= 2)
        {
            dest.copyFrom (0, 0, source, 0, 0, numSamples);
            dest.addFrom  (0, 0, source, 1, 0, numSamples);
            dest.applyGain (0, 0, numSamples, 0.5f);
            return;
        }

        for (int ch = 0; ch < destChannels; ++ch)
        {
            if (ch < sourceChannels)
                dest.copyFrom (ch, 0, source, ch, 0, numSamples);
            else if (sourceChannels == 1)
                dest.copyFrom (ch, 0, source, 0, 0, numSamples);
            else
                dest.clear (ch, 0, numSamples);
        }
    }
}

juce::AudioProcessor::BusesProperties WrapperProcessor::makeBuses()
{
    BusesProperties buses;

   #if ! ALTRA_IS_INSTRUMENT
    buses = buses.withInput ("Input", juce::AudioChannelSet::stereo(), true);
   #endif
    buses = buses.withInput ("Sidechain", juce::AudioChannelSet::stereo(), true);

    for (int pair = 0; pair < numOutputPairs; ++pair)
        buses = buses.withOutput ("Out " + juce::String (pair * 2 + 1) + "-" + juce::String (pair * 2 + 2),
                                  juce::AudioChannelSet::stereo(), true);

    return buses;
}

juce::VST3ClientExtensions* WrapperProcessor::getVST3ClientExtensions()
{
    return &vst3Extensions;
}

//==============================================================================
WrapperProcessor::WrapperProcessor()
    : AudioProcessor (makeBuses())
{
    juce::addDefaultFormatsToManager (formatManager);
    diagnostics::log ("instance created (" + juce::String (++liveInstances) + " alive)");
    startTimer (1000);
}

WrapperProcessor::~WrapperProcessor()
{
    const diagnostics::ScopedStep step ("instance deleting, hosting " + getHostedPluginName().quoted());

    cancelPendingUpdate();
    stopTimer();
    onStatusChanged = nullptr;

    // The editor must go before the plug-in it belongs to.
    destroyHostedEditor();

    if (hosted != nullptr)
    {
        hosted->removeListener (this);
        parameterBank.attach (nullptr);

        const diagnostics::ScopedStep deleting ("deleting hosted " + hosted->getName().quoted());
        hosted.reset();
    }

    diagnostics::log ("instance deleted (" + juce::String (--liveInstances) + " alive)");
}

//==============================================================================
bool WrapperProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto& out = layouts.getMainOutputChannelSet();

    if (! isMonoOrStereo (out))
        return false;

    for (int i = 1; i < layouts.outputBuses.size(); ++i)
        if (const auto& set = layouts.outputBuses.getReference (i); ! set.isDisabled() && ! isMonoOrStereo (set))
            return false;

    for (int i = 0; i < layouts.inputBuses.size(); ++i)
    {
        const auto& set = layouts.inputBuses.getReference (i);

        if (i == sidechainBus)
        {
            if (! set.isDisabled() && ! isMonoOrStereo (set))
                return false;
        }
        else if (set != out) // the effect's main input matches its main output
        {
            return false;
        }
    }

    return true;
}

WrapperProcessor::HostedRouting WrapperProcessor::configureBuses (juce::AudioPluginInstance& instance) const
{
    // Which of the hosted plug-in's inputs is its sidechain. JUCE doesn't tell us the VST3 bus
    // types, so go by the usual layouts: an effect's sidechain is its second input bus, and an
    // instrument's only input bus is a sidechain.
    HostedRouting result;
    const auto numInputs = instance.getBusCount (true);

    if (numInputs >= 2)
        result.sidechain = 1;
    else if (numInputs == 1 && instance.getPluginDescription().isInstrument)
        result.sidechain = 0;

   #if ! ALTRA_IS_INSTRUMENT
    if (numInputs >= 1 && result.sidechain != 0)
        result.mainInput = 0;
   #endif

    // Build the hosted layout one bus at a time, keeping each change only if the plug-in
    // accepts it, so one bus it refuses doesn't cost the others.
    auto layout = instance.getBusesLayout();

    const auto tryBus = [&] (bool isInput, int bus, const juce::AudioChannelSet& set)
    {
        if (bus < 0 || bus >= layout.getBuses (isInput).size() || set.isDisabled())
            return false;

        auto candidate = layout;
        candidate.getChannelSet (isInput, bus) = set;

        if (! instance.checkBusesLayoutSupported (candidate))
            return false;

        layout = candidate;
        return true;
    };

    const auto& ourMain = getChannelLayoutOfBus (false, 0);

    tryBus (false, 0, ourMain);
    tryBus (true, result.mainInput, ourMain);

    // Sidechains and extra outputs: stereo if the plug-in takes it, else its own default.
    if (result.sidechain >= 0 && ! tryBus (true, result.sidechain, juce::AudioChannelSet::stereo()))
        tryBus (true, result.sidechain, instance.getBus (true, result.sidechain)->getDefaultLayout());

    const auto numOutputs = std::min (instance.getBusCount (false), numOutputPairs);

    for (int bus = 1; bus < numOutputs; ++bus)
        if (! tryBus (false, bus, juce::AudioChannelSet::stereo()))
            tryBus (false, bus, instance.getBus (false, bus)->getDefaultLayout());

    if (! instance.setBusesLayout (layout))
    {
        DBG ("Hosted plug-in refused our bus layout; using its default layout.");
    }

    return result;
}

void WrapperProcessor::prepareHosted (juce::AudioPluginInstance& instance, double sampleRate, int maxBlockSize)
{
    instance.setRateAndBufferSizeDetails (sampleRate, maxBlockSize);
    instance.setNonRealtime (isNonRealtime());
    instance.prepareToPlay (sampleRate, maxBlockSize);

    const auto channels = std::max ({ instance.getTotalNumInputChannels(), instance.getTotalNumOutputChannels(),
                                      getTotalNumInputChannels(), getTotalNumOutputChannels(), 2 });
    scratch.setSize (channels, maxBlockSize, false, true, false);
}

void WrapperProcessor::prepareToPlay (double sampleRate, int maximumExpectedSamplesPerBlock)
{
    const juce::ScopedLock sl (audioLock);

    currentSampleRate = sampleRate;
    currentBlockSize = maximumExpectedSamplesPerBlock;
    prepared = true;

    if (hosted != nullptr)
    {
        prepareHosted (*hosted, sampleRate, maximumExpectedSamplesPerBlock);
        setLatencySamples (hosted->getLatencySamples());
    }
}

void WrapperProcessor::releaseResources()
{
    const juce::ScopedLock sl (audioLock);
    prepared = false;

    if (hosted != nullptr)
        hosted->releaseResources();
}

void WrapperProcessor::reset()
{
    const juce::ScopedLock sl (audioLock);

    if (hosted != nullptr)
        hosted->reset();
}

void WrapperProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;
    midiPublisher.beginBlock();
    const juce::ScopedTryLock tl (audioLock);

    const auto numSamples = buffer.getNumSamples();

    if (! tl.isLocked() || hosted == nullptr || ! prepared)
    {
        // The plug-in is being swapped (silence for a block), or nothing is loaded
        // (effects pass their main input through, instruments are silent).
       #if ALTRA_IS_INSTRUMENT
        buffer.clear();
       #else
        if (! tl.isLocked())
            buffer.clear();
        else // the main input is already in the main output's channels; silence the rest
            for (int ch = getChannelLayoutOfBus (false, 0).size(); ch < getTotalNumOutputChannels(); ++ch)
                buffer.clear (ch, 0, numSamples);
       #endif
        midi.clear();
        midiPublisher.publish (midi, numSamples);
        return;
    }

    auto& plugin = *hosted;
    const auto innerIns  = plugin.getTotalNumInputChannels();
    const auto innerOuts = plugin.getTotalNumOutputChannels();
    const auto innerChannels = std::max (innerIns, innerOuts);

    if (scratch.getNumChannels() < innerChannels || scratch.getNumSamples() < numSamples)
        scratch.setSize (std::max (innerChannels, scratch.getNumChannels()),
                         std::max (numSamples, scratch.getNumSamples()), false, true, true); // shouldn't happen

    juce::AudioBuffer<float> work (scratch.getArrayOfWritePointers(), innerChannels, numSamples);
    work.clear();

    // Inputs first: our input and output channels share `buffer`.
    const auto routeInput = [&] (int ourBus, int hostedBus)
    {
        if (ourBus < getBusCount (true) && hostedBus >= 0 && hostedBus < plugin.getBusCount (true))
        {
            auto dest = plugin.getBusBuffer (work, true, hostedBus);
            copyBus (getBusBuffer (buffer, true, ourBus), dest);
        }
    };

   #if ! ALTRA_IS_INSTRUMENT
    routeInput (0, routing.mainInput);
   #endif
    routeInput (sidechainBus, routing.sidechain);

    plugin.setPlayHead (getPlayHead());
    plugin.processBlock (work, midi);
    midiPublisher.publish (midi, numSamples); // midi now holds the plug-in's output

    // Output bus n of the plug-in goes to our output bus n; ours without a match are silent.
    const auto hostedOutputBuses = plugin.getBusCount (false);

    for (int bus = 0; bus < getBusCount (false); ++bus)
    {
        auto dest = getBusBuffer (buffer, false, bus);

        if (bus < hostedOutputBuses)
            copyBus (plugin.getBusBuffer (work, false, bus), dest);
        else
            dest.clear();
    }
}

//==============================================================================
juce::OwnedArray<juce::PluginDescription> WrapperProcessor::findPluginsInFile (const juce::File& file)
{
    JUCE_ASSERT_MESSAGE_THREAD
    juce::OwnedArray<juce::PluginDescription> results;

    for (auto* format : formatManager.getFormats())
        if (format->fileMightContainThisPluginType (file.getFullPathName()))
            format->findAllTypesForFile (results, file.getFullPathName());

    return results;
}

juce::String WrapperProcessor::loadPlugin (const juce::PluginDescription& description,
                                           const juce::MemoryBlock& stateToRestore)
{
    JUCE_ASSERT_MESSAGE_THREAD

    double sampleRate;
    int maxBlockSize;
    bool wasPrepared;

    {
        const juce::ScopedLock sl (audioLock);
        sampleRate = currentSampleRate;
        maxBlockSize = currentBlockSize;
        wasPrepared = prepared;
    }

    juce::String error;
    std::unique_ptr<juce::AudioPluginInstance> instance;

    {
        const diagnostics::ScopedStep step ("loading " + description.name.quoted());
        instance = formatManager.createPluginInstance (description, sampleRate, maxBlockSize, error);
    }

    if (instance == nullptr)
        return error.isNotEmpty() ? error : "Couldn't load " + description.name;

    const auto newRouting = configureBuses (*instance);

    if (! stateToRestore.isEmpty())
        instance->setStateInformation (stateToRestore.getData(), (int) stateToRestore.getSize());

    if (wasPrepared)
        prepareHosted (*instance, sampleRate, maxBlockSize);

    // The old editor must go before the old plug-in.
    destroyHostedEditor();

    std::unique_ptr<juce::AudioPluginInstance> old;

    {
        const juce::ScopedLock sl1 (stateLock);
        const juce::ScopedLock sl2 (audioLock);

        // If the host re-prepared us while the plug-in was loading, catch up.
        if (prepared && (! wasPrepared || sampleRate != currentSampleRate || maxBlockSize != currentBlockSize))
            prepareHosted (*instance, currentSampleRate, currentBlockSize);

        old = std::exchange (hosted, std::move (instance));
        routing = newRouting;
        missingPluginState.reset();
    }

    hosted->addListener (this);
    parameterBank.attach (hosted.get()); // before the old plug-in goes: the slots may point into it
    setLatencySamples (hosted->getLatencySamples());
    tailSeconds = hosted->getTailLengthSeconds();

    if (old != nullptr)
    {
        const diagnostics::ScopedStep step ("deleting hosted " + old->getName().quoted());
        old->removeListener (this);
        old->releaseResources();
        old.reset();
    }

    notifyStatusChanged();
    return {};
}

void WrapperProcessor::unloadPlugin()
{
    JUCE_ASSERT_MESSAGE_THREAD

    destroyHostedEditor();

    std::unique_ptr<juce::AudioPluginInstance> old;

    {
        const juce::ScopedLock sl1 (stateLock);
        const juce::ScopedLock sl2 (audioLock);
        old = std::move (hosted);
        routing = {};
        missingPluginState.reset();
    }

    parameterBank.attach (nullptr);

    if (old != nullptr)
    {
        const diagnostics::ScopedStep step ("deleting hosted " + old->getName().quoted());
        old->removeListener (this);
        old->releaseResources();
        old.reset();
    }

    setLatencySamples (0);
    tailSeconds = 0.0;
    notifyStatusChanged();
}

juce::String WrapperProcessor::getHostedPluginName() const
{
    return hosted != nullptr ? hosted->getName() : juce::String();
}

juce::String WrapperProcessor::getMissingPluginName() const
{
    if (missingPluginState != nullptr)
        if (auto* plugin = missingPluginState->getChildByName ("PLUGIN"))
            return plugin->getStringAttribute ("name");

    return {};
}

int WrapperProcessor::getHostedLatencySamples() const
{
    return hosted != nullptr ? hosted->getLatencySamples() : 0;
}

void WrapperProcessor::audioProcessorChanged (juce::AudioProcessor* processor, const juce::AudioProcessorListener::ChangeDetails& details)
{
    // May arrive on any thread, including the audio thread: hand it to the message thread.
    if (details.latencyChanged && processor == hosted.get())
    {
        latencyDirty = true;
        triggerAsyncUpdate();
    }

    if (details.parameterInfoChanged && processor == hosted.get())
    {
        parameterNamesDirty = true;
        triggerAsyncUpdate();
    }
}

// The hosted plug-in's parameters, passed on to the host through the parameter bank. Any thread.
void WrapperProcessor::audioProcessorParameterChanged (juce::AudioProcessor* processor, int index, float newValue)
{
    parameterBank.hostedValueChanged (processor, index, newValue);
}

void WrapperProcessor::audioProcessorParameterChangeGestureBegin (juce::AudioProcessor* processor, int index)
{
    parameterBank.hostedGesture (processor, index, true);
}

void WrapperProcessor::audioProcessorParameterChangeGestureEnd (juce::AudioProcessor* processor, int index)
{
    parameterBank.hostedGesture (processor, index, false);
}

//==============================================================================
void WrapperProcessor::ensureParkingWindow()
{
    if (editorWindow != nullptr)
        return;

    editorWindow = std::make_unique<HostedEditorWindow>();
    editorWindow->addToDesktop();   // hidden: a parked editor still needs a native window to live in
}

bool WrapperProcessor::buildHostedEditor (juce::Component* slot)
{
    JUCE_ASSERT_MESSAGE_THREAD

    if (hostedEditor != nullptr)
        return true;

    if (hosted == nullptr)
        return false;

    // This is the expensive part, paid once per plug-in instance.
    const diagnostics::ScopedStep step ("opening editor of " + hosted->getName().quoted());
    hostedEditor.reset (hosted->hasEditor() ? hosted->createEditorAndMakeActive()
                                            : new juce::GenericAudioProcessorEditor (*hosted));

    if (hostedEditor == nullptr)
    {
        hostedEditorFailed = true;
        return false;
    }

    ensureParkingWindow();

    if (slot != nullptr)
    {
        slot->addAndMakeVisible (*hostedEditor);
        dockSlot = slot;
    }
    else
    {
        editorWindow->hold (*hostedEditor);
    }

    return true;
}

void WrapperProcessor::dockHostedEditor (juce::Component& slot)
{
    JUCE_ASSERT_MESSAGE_THREAD

    if (hostedEditor == nullptr || dockSlot == &slot)
        return;

    editorWindow->release();
    slot.addAndMakeVisible (*hostedEditor); // only reparents the plug-in's native window
    dockSlot = &slot;
}

void WrapperProcessor::parkHostedEditor()
{
    JUCE_ASSERT_MESSAGE_THREAD

    if (hostedEditor == nullptr || dockSlot == nullptr)
        return;

    dockSlot->removeChildComponent (hostedEditor.get());
    dockSlot = nullptr;
    editorWindow->hold (*hostedEditor);
}

void WrapperProcessor::setCollapsed (bool shouldBeCollapsed)
{
    JUCE_ASSERT_MESSAGE_THREAD

    if (collapsed == shouldBeCollapsed)
        return;

    collapsed = shouldBeCollapsed;
    notifyStatusChanged();
}

void WrapperProcessor::destroyHostedEditor()
{
    if (dockSlot != nullptr && hostedEditor != nullptr)
        dockSlot->removeChildComponent (hostedEditor.get());

    dockSlot = nullptr;

    if (editorWindow != nullptr)
        editorWindow->release();

    // The editor goes before the plug-in it belongs to, and before the window it was parked in.
    if (hostedEditor != nullptr)
    {
        const diagnostics::ScopedStep step ("deleting hosted editor");
        hostedEditor.reset();
    }

    editorWindow.reset();
    hostedEditorFailed = false;
}

juce::String WrapperProcessor::getTrackName() const
{
    const juce::ScopedLock sl (pendingLock);
    return trackName;
}

std::optional<juce::Colour> WrapperProcessor::getTrackColour() const
{
    const juce::ScopedLock sl (pendingLock);
    return trackColour;
}

void WrapperProcessor::updateTrackProperties (const TrackProperties& properties)
{
    // May come from any thread.
    {
        const juce::ScopedLock sl (pendingLock);
        // Live sends the name and the colour in separate calls, so only change what's given.
        if (properties.name.has_value())
            trackName = *properties.name;

        if (properties.colourARGB.has_value())
            trackColour = juce::Colour (*properties.colourARGB);
    }

    juce::String message ("track properties: name ");
    message << (properties.name.has_value() ? properties.name->quoted() : juce::String ("(none)"));

    if (properties.colourARGB.has_value())
        message << ", colour " << juce::Colour (*properties.colourARGB).toDisplayString (false);

    diagnostics::log (message);
    trackDirty = true;
    triggerAsyncUpdate();
}

//==============================================================================
void WrapperProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    const juce::ScopedLock sl (stateLock);

    juce::XmlElement root (stateTag);
    root.setAttribute ("version", 1);
    root.setAttribute ("busId", juce::String::toHexString ((juce::int64) midiPublisher.getId()));

    if (hosted != nullptr)
    {
        root.addChildElement (hosted->getPluginDescription().createXml().release());

        juce::MemoryBlock hostedState;
        hosted->getStateInformation (hostedState);
        root.createNewChildElement (hostedStateTag)->addTextElement (hostedState.toBase64Encoding());
    }
    else if (missingPluginState != nullptr)
    {
        // Pass the unloadable plug-in's state through untouched.
        for (auto* child : missingPluginState->getChildIterator())
            if (! child->hasTagName (windowTag))
                root.addChildElement (new juce::XmlElement (*child));
    }

    auto* window = root.createNewChildElement (windowTag);
    window->setAttribute ("collapsed", collapsed);
    window->setAttribute ("slim", slimCollapsed);

    const auto savePosition = [window] (const char* prefix, const std::optional<juce::Point<int>>& position)
    {
        if (position.has_value())
        {
            window->setAttribute (juce::String (prefix) + "X", position->x);
            window->setAttribute (juce::String (prefix) + "Y", position->y);
        }
    };

    savePosition ("expanded", expandedPosition);
    savePosition ("collapsed", collapsedPosition);

    copyXmlToBinary (root, destData);
}

void WrapperProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    auto xml = getXmlFromBinary (data, sizeInBytes);

    if (xml == nullptr || ! xml->hasTagName (stateTag))
        return;

    {
        const juce::ScopedLock sl (pendingLock);
        pendingState = std::move (xml);
    }

    // Plug-ins must be created on the message thread.
    if (juce::MessageManager::existsAndIsCurrentThread())
        applyPendingState();
    else
        triggerAsyncUpdate();
}

void WrapperProcessor::applyPendingState()
{
    JUCE_ASSERT_MESSAGE_THREAD

    std::unique_ptr<juce::XmlElement> xml;

    {
        const juce::ScopedLock sl (pendingLock);
        xml = std::move (pendingState);
    }

    if (xml == nullptr)
        return;

    if (xml->hasAttribute ("busId"))
        midiPublisher.setId ((uint64_t) xml->getStringAttribute ("busId").getHexValue64());

    // Older Sets also stored the popped-out window's position here; it's ignored now.
    if (auto* window = xml->getChildByName (windowTag))
    {
        collapsed = window->getBoolAttribute ("collapsed");
        // Older builds saved a snap setting per instance ("snap", "snapMode"); it's global now.
        slimCollapsed = window->getBoolAttribute ("slim", true);

        const auto loadPosition = [window] (const char* prefix) -> std::optional<juce::Point<int>>
        {
            const auto x = juce::String (prefix) + "X", y = juce::String (prefix) + "Y";

            if (! window->hasAttribute (x) || ! window->hasAttribute (y))
                return std::nullopt;

            return juce::Point<int> (window->getIntAttribute (x), window->getIntAttribute (y));
        };

        expandedPosition = loadPosition ("expanded");
        collapsedPosition = loadPosition ("collapsed");
    }

    auto* pluginXml = xml->getChildByName ("PLUGIN");
    juce::PluginDescription description;

    if (pluginXml == nullptr || ! description.loadFromXml (*pluginXml))
    {
        unloadPlugin();
        return;
    }

    juce::MemoryBlock hostedState;
    hostedState.fromBase64Encoding (xml->getChildElementAllSubText (hostedStateTag, {}));

    // Same plug-in already loaded: restore its state in place and keep its editor.
    if (hosted != nullptr && hosted->getPluginDescription().isDuplicateOf (description))
    {
        if (! hostedState.isEmpty())
            hosted->setStateInformation (hostedState.getData(), (int) hostedState.getSize());

        notifyStatusChanged();
        return;
    }

    const auto error = loadPlugin (description, hostedState);

    if (error.isNotEmpty())
    {
        DBG ("Couldn't restore hosted plug-in: " << error);
        unloadPlugin();
        missingPluginState = std::move (xml);
        notifyStatusChanged();
    }
}

void WrapperProcessor::handleAsyncUpdate()
{
    applyPendingState();

    if (latencyDirty.exchange (false) && hosted != nullptr)
    {
        setLatencySamples (hosted->getLatencySamples());
        tailSeconds = hosted->getTailLengthSeconds();
        notifyStatusChanged();
    }

    if (parameterNamesDirty.exchange (false))
        parameterBank.refreshNames();

    if (trackDirty.exchange (false))
        notifyStatusChanged();
}

void WrapperProcessor::timerCallback()
{
    const auto track = getTrackName();
    const auto plugin = isPluginLoaded() ? getHostedPluginName() : juce::String();

    if (track != busTrackName || plugin != busPluginName)
    {
        busTrackName = track;
        busPluginName = plugin;
        midiPublisher.setNames (track, plugin);
    }
}

void WrapperProcessor::notifyStatusChanged()
{
    juce::NullCheckedInvocation::invoke (onStatusChanged);
}

juce::AudioProcessorEditor* WrapperProcessor::createEditor()
{
    return new WrapperEditor (*this);
}

} // namespace altra

//==============================================================================
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new altra::WrapperProcessor();
}
