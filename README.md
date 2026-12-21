# Legato Labz Shaper

## Build (on a Mac with Xcode and CMake)
    cmake -B build -G Xcode
    cmake --build build --config Release

## Install
Logic Pro: copy both .component bundles from build/ShaperAU*_artefacts/Release/AU/ to
~/Library/Audio/Plug-Ins/Components/, restart Logic. Check with: auval -a | grep Llbz

Pro Tools: sudo cp -R "build/ShaperAAX_artefacts/Release/AAX/Legato Labz Shaper.aaxplugin" \
  "/Library/Application Support/Avid/Audio/Plug-Ins/"
Retail Pro Tools only loads AAX signed with PACE/iLok tools (apply through Avid's developer program).
Unsigned builds load only in Pro Tools Developer.

## Use
- Trigger Sync: follows the tempo. Audio: choose a sidechain (key) input. MIDI: send notes.
- In Logic, MIDI triggering needs the "MIDI" version (AU MIDI-controlled Effects, instrument slot).
- Drag the display left/right for slope, up/down for shift.
