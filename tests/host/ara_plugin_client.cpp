// The ARA library's plug-in side (ARAPlug.cpp etc.), which JUCE compiles into each plug-in format
// target, for the host tests that link the plug-in's shared code directly. (The format macro only
// satisfies JUCE's settings check; nothing format specific is compiled here.)
#ifndef JucePlugin_Build_VST3
 #define JucePlugin_Build_VST3 1
#endif
#include <juce_audio_plugin_client/juce_audio_plugin_client_ARA.cpp>
