# DOOF

A kick-drum synthesizer: up to five layers of synthesized body and transient, mixed into one kick and shaped by FX, an EQ and a limiter.

## Language

### The sound

**Kick**:
The finished sound of one note: every audible layer, after the FX and the Output EQ.
_Avoid_: drum, hit (for the sound itself)

**Patch**:
The complete set of settings that defines a kick.
_Avoid_: sound, program

**Preset**:
A patch saved to a file so it can be loaded again.
_Avoid_: bank (a bank is a folder of presets)

### Layers

**Layer**:
One of five sound sources mixed into the kick; each is Off, a Sub layer or a Click layer.
_Avoid_: voice, track, channel

**Sub layer**:
A layer that synthesizes the kick's body from a pitch envelope and an amp envelope.
_Avoid_: oscillator, bass layer

**Click layer**:
A layer that plays the kick's transient: a built-in click, a noise burst or a sample.
_Avoid_: transient layer, attack layer

**Sample slot**:
One of the fixed places a Click layer's samples are kept in.
_Avoid_: slot (on its own: ambiguous with FX slot)

### FX

**Route**:
Where a layer's signal goes before the Master channel: Dry, Insert A, Insert B or Both.
_Avoid_: send, assign

**FX channel**:
Insert A, Insert B or the Master channel: an ordered chain of six FX slots.
_Avoid_: bus, rack

**Insert**:
Insert A or Insert B, the FX channels that only the layers routed to them pass through.
_Avoid_: send, aux

**Master channel**:
The FX channel every layer passes through, after the inserts.
_Avoid_: master bus, master FX

**FX slot**:
One of the six positions in an FX channel, holding one module or nothing.
_Avoid_: slot (on its own: ambiguous with sample slot)

**Module**:
An effect that can be loaded into an FX slot, such as Clip, Compressor or Reverb.
_Avoid_: plugin, effect unit, device

**Macro**:
One of four knobs that each move any number of FX slot controls at once.
_Avoid_: modulator, LFO

**Assignment**:
The link from one macro to one FX slot control, with its depth.
_Avoid_: mapping, modulation route

**3-Band EQ**:
The EQ module: two shelves and a bell that can sit in any FX slot.
_Avoid_: EQ (on its own), slot EQ

### Output EQ and analyzer

**Output EQ**:
The eight-band EQ after the Master channel that shapes the whole kick, on its own page with the analyzer.
_Avoid_: master EQ, main EQ, EQ (on its own)

**Band**:
One of the Output EQ's eight filters, each with its own type, frequency, gain, Q and on/off.
_Avoid_: filter, node, point

**Band count**:
How many of the Output EQ's bands are in use: 3, 4 or 8.
_Avoid_: mode, EQ size, 3-band EQ (that is the module)

**Band type**:
The shape a band applies: Bell, Low Shelf, High Shelf, Low Cut, High Cut or Notch.
_Avoid_: filter type, mode

**Analyzer**:
The live spectrum display on the Output EQ's page, with the Output EQ's curve drawn over it.
_Avoid_: spectrum analyser, FFT, scope

**Output trace**:
The analyzer's filled spectrum of what leaves the Output EQ.
_Avoid_: post trace, wet trace, live trace

**Input trace**:
The analyzer's faint line showing what enters the Output EQ.
_Avoid_: pre trace, dry trace

**Hit**:
One playing of the kick, from a note-on (or, once triggering exists, a detected sidechain transient) until the next hit or the end of its tail.
_Avoid_: trigger, note (for the occurrence)

**Peak hold**:
The analyzer line showing the highest level each frequency of the output trace reached during the current hit.
_Avoid_: freeze, max trace, hold trace
