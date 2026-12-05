#pragma once

// AnalyzerViewPrefs — the EQ page's two analyzer switches: whether the input trace and the peak
// hold are drawn (§6 Phase 8). Saved with the patch, like a layer's Log Scale (user decision
// 2026-12-05), so they live in the processor rather than the editor, which the host may close at
// any time.
//
// Plain values with no JUCE dependency, same reasoning as LayerViewPrefs. The defaults - both
// shown - are what a preset written before these existed is taken to mean.
struct AnalyzerViewPrefs
{
    bool inputTrace = true;   // the faint line of what enters the Output EQ
    bool peakHold   = true;   // the per-hit peak-hold line
};
