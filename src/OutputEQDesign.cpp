#include "OutputEQDesign.h"
#include <cmath>
#include <complex>

namespace OutputEQ
{
namespace
{
    constexpr double kPi = 3.14159265358979323846;

    // ── Analog prototypes ────────────────────────────────────────────────────────────────────────
    //
    // The cookbook's (Bristow-Johnson's) analog bells and shelves, normalised to the band frequency
    // w0, with A = 10^(dB/40) so the bell's peak and the shelf's plateau are A^2:
    //   bell        (s^2 + s A/Q + 1) / (s^2 + s/(A Q) + 1)
    //   low shelf   A (s^2 + s sqrt(A)/Q + A) / (A s^2 + s sqrt(A)/Q + 1)
    //   high shelf  A (A s^2 + s sqrt(A)/Q + 1) / (s^2 + s sqrt(A)/Q + A)
    // Each with A swapped for 1/A is exactly its reciprocal, which the design below relies on.

    // |H|^2 at x = w / w0.
    double analogPower(BandType type, double x, double q, double A) noexcept
    {
        const double x2 = x * x;

        if (type == BandType::bell)
        {
            const double u = (1.0 - x2) * (1.0 - x2);
            const double num = u + (A * x / q) * (A * x / q);
            const double den = u + (x / (A * q)) * (x / (A * q));
            return num / den;
        }

        const double k = A / (q * q) * x2;

        if (type == BandType::lowShelf)
            return A * A * ((A - x2) * (A - x2) + k) / ((1.0 - A * x2) * (1.0 - A * x2) + k);

        if (type == BandType::highShelf)
            return A * A * ((1.0 - A * x2) * (1.0 - A * x2) + k) / ((A - x2) * (A - x2) + k);

        return 1.0;
    }

    // The analog prototype's pole pair, as a frequency (relative to w0) and a Q.
    void analogPoles(BandType type, double q, double A, double& relativeFrequency, double& poleQ) noexcept
    {
        relativeFrequency = 1.0;
        poleQ = q;

        if (type == BandType::bell)
            poleQ = A * q;
        else if (type == BandType::lowShelf)
            relativeFrequency = 1.0 / std::sqrt(A);
        else if (type == BandType::highShelf)
            relativeFrequency = std::sqrt(A);
    }

    // ── Exactly mapped poles ─────────────────────────────────────────────────────────────────────
    //
    // An analog pole pair at wp (radians per sample) with quality qp, mapped by z = e^(sT). Kept as
    // the poles themselves rather than only as a1 and a2, so the denominator's power at any
    // frequency can be evaluated without cancellation: at 20 Hz and 192 kHz, 1 + a1 + a2 is the
    // difference of numbers near 1 and 2 and would keep only half its digits.
    // Each pole is held as e^(-decay) (and an angle), so 1 - |p| comes from expm1(-decay) exactly.
    struct PolePair
    {
        bool complex = true;
        double decay = 0.0, angle = 0.0;    // complex pair: e^(-decay) e^(+-j angle)
        double decay1 = 0.0, decay2 = 0.0;  // real pair (overdamped, Q < 0.5): e^(-decay1), e^(-decay2)
        double a1 = 0.0, a2 = 0.0;
    };

    PolePair mapPoles(double wp, double qp) noexcept
    {
        PolePair poles;
        const double zeta = 1.0 / (2.0 * qp);

        if (zeta < 1.0)
        {
            poles.decay = zeta * wp;
            poles.angle = std::sqrt(1.0 - zeta * zeta) * wp;
            const double radius = std::exp(-poles.decay);
            poles.a1 = -2.0 * radius * std::cos(poles.angle);
            poles.a2 = radius * radius;
        }
        else
        {
            poles.complex = false;
            const double spread = std::sqrt(zeta * zeta - 1.0);
            poles.decay1 = (zeta - spread) * wp;
            poles.decay2 = (zeta + spread) * wp;
            const double p1 = std::exp(-poles.decay1), p2 = std::exp(-poles.decay2);
            poles.a1 = -(p1 + p2);
            poles.a2 = p1 * p2;
        }

        return poles;
    }

    // |1 - p e^-jw|^2 for a pole p = e^(-decay) e^(j angle), evaluated at angle - w = offset:
    // (1 - |p|)^2 + 4 |p| sin^2(offset / 2), so nothing near 1 is subtracted from something near 1.
    double factorPower(double decay, double offset) noexcept
    {
        const double s = std::sin(0.5 * offset);
        const double oneMinusR = -std::expm1(-decay);
        return oneMinusR * oneMinusR + 4.0 * std::exp(-decay) * s * s;
    }

    // |A(e^jw)|^2 of the mapped denominator 1 + a1 z^-1 + a2 z^-2.
    double denominatorPower(const PolePair& poles, double w) noexcept
    {
        if (poles.complex)
            return factorPower(poles.decay, poles.angle - w) * factorPower(poles.decay, poles.angle + w);

        return factorPower(poles.decay1, w) * factorPower(poles.decay2, w);
    }

    // ── The matched numerator ────────────────────────────────────────────────────────────────────
    //
    // For any second-order polynomial c0 + c1 z^-1 + c2 z^-2, with phi1 = sin^2(w/2), phi0 = 1 -
    // phi1 and phi2 = 4 phi0 phi1:
    //   |C(e^jw)|^2 = C0 phi0 + C1 phi1 + C2 phi2,  C0 = (c0+c1+c2)^2, C1 = (c0-c1+c2)^2, C2 = -4 c0 c2
    // (Vicanek, "Matched Second Order Digital Filters", 2016). So three magnitudes fix C0..C2, and
    // C0..C2 give back the minimum-phase c0..c2. False when no real polynomial has that magnitude.
    bool numeratorFromPower(double B0, double B1, double B2, Section& out) noexcept
    {
        if (! (B0 >= 0.0 && B1 >= 0.0) || ! std::isfinite(B2))
            return false;

        const double s0 = std::sqrt(B0), s1 = std::sqrt(B1);
        const double w = 0.5 * (s0 + s1);
        const double discriminant = w * w + B2;

        if (! (discriminant > 0.0) || ! (w > 0.0))
            return false;

        out.b0 = 0.5 * (w + std::sqrt(discriminant));
        out.b1 = 0.5 * (s0 - s1);
        out.b2 = -B2 / (4.0 * out.b0);
        return std::isfinite(out.b0) && std::isfinite(out.b1) && std::isfinite(out.b2);
    }

    // A filter's reciprocal: numerator and denominator swap, renormalised so a0 = 1. Stable
    // because the matched numerator above is minimum phase.
    Section reciprocal(const Section& s) noexcept
    {
        return { 1.0 / s.b0, s.a1 / s.b0, s.a2 / s.b0, s.b1 / s.b0, s.b2 / s.b0 };
    }

    // The cookbook design, for the one case the matched design cannot express (a magnitude no real
    // second-order polynomial has). Not reached anywhere in the tested range; kept so that a
    // corner of the parameter space degrades to the ordinary filter rather than to silence.
    Section cookbook(BandType type, double w0, double q, double A) noexcept
    {
        const double c = std::cos(w0), alpha = std::sin(w0) / (2.0 * q);
        double b0 = 1.0, b1 = 0.0, b2 = 0.0, a0 = 1.0, a1 = 0.0, a2 = 0.0;

        if (type == BandType::bell)
        {
            b0 = 1.0 + alpha * A;  b1 = -2.0 * c;  b2 = 1.0 - alpha * A;
            a0 = 1.0 + alpha / A;  a1 = -2.0 * c;  a2 = 1.0 - alpha / A;
        }
        else
        {
            const double t = 2.0 * std::sqrt(A) * alpha;
            const double sign = type == BandType::lowShelf ? 1.0 : -1.0;
            b0 = A * ((A + 1.0) - sign * (A - 1.0) * c + t);
            b1 = sign * 2.0 * A * ((A - 1.0) - sign * (A + 1.0) * c);
            b2 = A * ((A + 1.0) - sign * (A - 1.0) * c - t);
            a0 = (A + 1.0) + sign * (A - 1.0) * c + t;
            a1 = -sign * 2.0 * ((A - 1.0) + sign * (A + 1.0) * c);
            a2 = (A + 1.0) + sign * (A - 1.0) * c - t;
        }

        return { b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0 };
    }

    // Fits the numerator's power |B|^2 = c0 + c1 u + c2 u^2, u = sin^2(w/2), to the analog target
    // |H|^2 |A|^2 at DC, at w0 and at w3, by divided differences in u: at a low band the three
    // points are all near u = 0, and solving the plain 3x3 system there would lose most of its
    // digits. Returns the B0/B1/B2 form numeratorFromPower takes.
    bool fitNumerator(BandType type, double w0, double q, double A, const PolePair& poles, double w3,
                      Section& out) noexcept
    {
        auto target = [&](double w) { return analogPower(type, w / w0, q, A) * denominatorPower(poles, w); };

        const double c0 = target(0.0);
        const double u0 = std::sin(0.5 * w0) * std::sin(0.5 * w0);
        const double u3 = std::sin(0.5 * w3) * std::sin(0.5 * w3);
        if (! (u3 - u0 > 1.0e-6 * u0 || u0 - u3 > 1.0e-6 * u0))
            return false;

        const double y0 = (target(w0) - c0) / u0;
        const double y3 = (target(w3) - c0) / u3;
        const double c2 = (y3 - y0) / (u3 - u0);
        const double c1 = y0 - c2 * u0;

        // |B|^2 at u = 0 is B0, at u = 1 (Nyquist) is B1, and its u^2 term is -4 B2.
        return numeratorFromPower(c0, c0 + c1 + c2, -0.25 * c2, out);
    }

    // The third match point's ceiling: 0.9 x Nyquist, rising to Nyquist itself for the highest
    // bands so that it always stays clear of w0 (at most 0.96 x Nyquist, from the 0.48 x fs clamp).
    double thirdPointCeiling(double w0) noexcept
    {
        const double rise = juce::jlimit(0.0, 1.0, (w0 - 0.85 * kPi) / (0.11 * kPi));
        return (0.9 + 0.1 * rise) * kPi;
    }

    // A bell or shelf, matched to its analog prototype.
    //
    // The poles are mapped exactly. The numerator is matched in magnitude at DC and at w0, which
    // pins the band's gain at its frequency (a bell's peak, a shelf's half-gain corner), and at a
    // third point: Nyquist for a bell, whose zeros sit at w0 too; for a shelf, its zero pair's own
    // frequency (capped below Nyquist), where a resonant shelf's dip or bump is. Matching a shelf at
    // Nyquist instead loses that feature and, at Q 2 and up, lands further from analog than the
    // cookbook does (Phase8DesignTest (c) found 132 such cases).
    Section matched(BandType type, double w0, double q, double gainDb) noexcept
    {
        const double A = std::pow(10.0, gainDb / 40.0);

        // Design the variant whose pole pair sits at or below w0, where the poles carry the narrow
        // feature exactly: a bell or low shelf as a boost, a high shelf as a cut. The other sign
        // is its reciprocal. In that variant a shelf's zero pair sits above w0.
        const bool flip = (type == BandType::highShelf) ? (A > 1.0) : (A < 1.0);
        const double Ad = flip ? 1.0 / A : A;

        double relativeFrequency = 1.0, poleQ = q;
        analogPoles(type, q, Ad, relativeFrequency, poleQ);
        const auto poles = mapPoles(relativeFrequency * w0, poleQ);

        Section section;
        section.a1 = poles.a1;
        section.a2 = poles.a2;

        bool fitted = false;
        if (type != BandType::bell)
        {
            const double zeroFrequency = type == BandType::lowShelf ? w0 * std::sqrt(Ad) : w0 / std::sqrt(Ad);
            fitted = fitNumerator(type, w0, q, Ad, poles, std::min(zeroFrequency, thirdPointCeiling(w0)), section);
        }

        // A bell; or a shelf so resonant (Q 6 and up, in the top octaves) that no real numerator
        // has that magnitude at its zero frequency - matched at Nyquist instead, which always is.
        if (! fitted)
            fitted = fitNumerator(type, w0, q, Ad, poles, kPi, section);

        if (! fitted)
            return cookbook(type, w0, q, A);

        return flip ? reciprocal(section) : section;
    }

    // One Butterworth-style section of a cut, by the bilinear transform with the corner prewarped.
    Section cutSection(bool highCut, double w0, double q) noexcept
    {
        const double k = std::tan(0.5 * w0);
        const double norm = 1.0 / (1.0 + k / q + k * k);

        Section s;
        s.a1 = 2.0 * (k * k - 1.0) * norm;
        s.a2 = (1.0 - k / q + k * k) * norm;

        if (highCut)
        {
            s.b0 = k * k * norm;
            s.b1 = 2.0 * s.b0;
        }
        else
        {
            s.b0 = norm;
            s.b1 = -2.0 * s.b0;
        }

        s.b2 = s.b0;
        return s;
    }

    // The sections' Qs for a cut: a Butterworth cascade, Q_k = 1 / (2 cos((2k-1) pi / 2N)), whose
    // highest-Q section carries the band's resonance - so Q 0.71 is exactly Butterworth (-3 dB at
    // the corner, no peak) at every slope, and more Q is a peak at the corner.
    double cutSectionQ(int sectionIndex, int numSectionsInCut, double q) noexcept
    {
        const int order = 2 * numSectionsInCut;
        const double butterworth = 1.0 / (2.0 * std::cos((2.0 * sectionIndex + 1.0) * kPi / (2.0 * order)));
        return sectionIndex == numSectionsInCut - 1 ? butterworth * (q / kFlatQ) : butterworth;
    }

    // A notch: exactly mapped poles, zeros on the unit circle at w0, unity gain at DC.
    Section notch(double w0, double q) noexcept
    {
        const auto poles = mapPoles(w0, q);
        const double s = std::sin(0.5 * w0);
        const double gain = std::sqrt(denominatorPower(poles, 0.0)) / (4.0 * s * s);   // A(1) / B(1)

        return { gain, -2.0 * gain * std::cos(w0), gain, poles.a1, poles.a2 };
    }

    double analogSectionCutPower(bool highCut, double x, double q) noexcept
    {
        const double x2 = x * x;
        const double den = (1.0 - x2) * (1.0 - x2) + x2 / (q * q);
        return highCut ? 1.0 / den : x2 * x2 / den;
    }
}

juce::StringArray bandTypeChoices()
{
    return { "Bell", "Low Shelf", "High Shelf", "Low Cut", "High Cut", "Notch" };
}

juce::StringArray slopeChoices()
{
    return { "12 dB/oct", "24 dB/oct", "48 dB/oct" };
}

juce::StringArray bandCountChoices()
{
    return { "3", "4", "8" };
}

int bandCountFromIndex(int choiceIndex) noexcept
{
    static constexpr int counts[] { 3, 4, 8 };
    return counts[juce::jlimit(0, 2, choiceIndex)];
}

BandSettings defaultBand(int band) noexcept
{
    struct Default { BandType type; double frequency; };
    static constexpr Default defaults[kMaxBands] {
        { BandType::lowShelf,  60.0   },
        { BandType::bell,      250.0  },
        { BandType::highShelf, 8000.0 },
        { BandType::bell,      2500.0 },
        { BandType::bell,      120.0  },
        { BandType::bell,      600.0  },
        { BandType::bell,      1200.0 },
        { BandType::bell,      5000.0 },
    };

    const auto& d = defaults[juce::jlimit(0, kMaxBands - 1, band)];

    BandSettings settings;
    settings.type = d.type;
    settings.frequency = d.frequency;
    settings.gainDb = 0.0;
    settings.q = d.type == BandType::bell ? 1.0 : kFlatQ;
    settings.slope = Slope::db24;
    return settings;
}

bool usesGain(BandType type) noexcept
{
    return type == BandType::bell || type == BandType::lowShelf || type == BandType::highShelf;
}

bool usesSlope(BandType type) noexcept
{
    return type == BandType::lowCut || type == BandType::highCut;
}

bool isFlat(const BandSettings& band) noexcept
{
    return usesGain(band.type) && juce::exactlyEqual(band.gainDb, 0.0);
}

int numSections(BandType type, Slope slope) noexcept
{
    if (! usesSlope(type))
        return 1;

    if (slope == Slope::db12) return 1;
    if (slope == Slope::db24) return 2;
    return 4;
}

Design design(const BandSettings& band, double sampleRate) noexcept
{
    const double frequency = juce::jlimit(kMinFrequency, 0.48 * sampleRate, band.frequency);
    const double w0 = 2.0 * kPi * frequency / sampleRate;
    const double q = juce::jlimit(kMinQ, kMaxQ, band.q);
    const double gainDb = juce::jlimit(-kMaxGainDb, kMaxGainDb, band.gainDb);

    Design result;
    result.numSections = numSections(band.type, band.slope);

    if (usesSlope(band.type))
    {
        for (int i = 0; i < result.numSections; ++i)
            result.sections[(size_t) i] = cutSection(band.type == BandType::highCut, w0,
                                                     cutSectionQ(i, result.numSections, q));
    }
    else if (band.type == BandType::notch)
    {
        result.sections[0] = notch(w0, q);
    }
    else
    {
        result.sections[0] = matched(band.type, w0, q, gainDb);
    }

    return result;
}

double magnitude(const Design& d, double hz, double sampleRate) noexcept
{
    const double w = 2.0 * kPi * hz / sampleRate;
    const std::complex<double> z1 = std::polar(1.0, -w), z2 = z1 * z1;

    double result = 1.0;
    for (int i = 0; i < d.numSections; ++i)
    {
        const auto& s = d.sections[(size_t) i];
        result *= std::abs(s.b0 + s.b1 * z1 + s.b2 * z2) / std::abs(1.0 + s.a1 * z1 + s.a2 * z2);
    }
    return result;
}

double magnitudeDb(const Design& d, double hz, double sampleRate) noexcept
{
    return 20.0 * std::log10(juce::jmax(1.0e-12, magnitude(d, hz, sampleRate)));
}

double analogMagnitude(const BandSettings& band, double hz) noexcept
{
    const double x = hz / juce::jmax(kMinFrequency, band.frequency);
    const double q = juce::jlimit(kMinQ, kMaxQ, band.q);

    if (usesSlope(band.type))
    {
        const int sections = numSections(band.type, band.slope);
        double power = 1.0;
        for (int i = 0; i < sections; ++i)
            power *= analogSectionCutPower(band.type == BandType::highCut, x, cutSectionQ(i, sections, q));
        return std::sqrt(power);
    }

    if (band.type == BandType::notch)
    {
        const double x2 = x * x;
        return std::abs(1.0 - x2) / std::sqrt((1.0 - x2) * (1.0 - x2) + x2 / (q * q));
    }

    const double A = std::pow(10.0, juce::jlimit(-kMaxGainDb, kMaxGainDb, band.gainDb) / 40.0);
    return std::sqrt(analogPower(band.type, x, q, A));
}

juce::String frequencyText(double hz)
{
    auto threeFigures = [](double v)
    {
        return juce::String(v, v < 10.0 ? 2 : (v < 100.0 ? 1 : 0));
    };

    return hz >= 1000.0 ? threeFigures(hz / 1000.0) + " kHz" : threeFigures(hz) + " Hz";
}

juce::String gainText(double db)
{
    return (db > 0.05 ? "+" : "") + juce::String(std::abs(db) < 0.05 ? 0.0 : db, 1) + " dB";
}

juce::String qText(double q)
{
    return juce::String(q, 2);
}

double frequencyFromText(const juce::String& text)
{
    const auto trimmed = text.trim().toLowerCase();
    const double value = trimmed.getDoubleValue();
    return trimmed.containsChar('k') ? value * 1000.0 : value;
}
}
