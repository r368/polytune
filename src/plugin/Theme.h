#pragma once
#include <juce_graphics/juce_graphics.h>

namespace colours
{
    const juce::Colour bg       { 0xff111318 };
    const juce::Colour panel    { 0xff1a1d24 };
    const juce::Colour panelHi  { 0xff242833 };
    const juce::Colour text     { 0xffe6e8ee };
    const juce::Colour dim      { 0xff7d8494 };
    const juce::Colour accent   { 0xff2ee6c5 };
    const juce::Colour accent2  { 0xffff4f9a };

    inline juce::Colour voice (int v)
    {
        static const juce::Colour c[] { juce::Colour (0xff2ee6c5), juce::Colour (0xffff4f9a), juce::Colour (0xffffc44f),
                                        juce::Colour (0xff6f8bff), juce::Colour (0xffb66bff), juce::Colour (0xff6bff8a),
                                        juce::Colour (0xffff8a4f), juce::Colour (0xff4fd8ff) };
        return c[((v % 8) + 8) % 8];
    }
}

inline const juce::StringArray& noteNameList()
{
    static const juce::StringArray n { "C","C#","D","D#","E","F","F#","G","G#","A","A#","B" };
    return n;
}
