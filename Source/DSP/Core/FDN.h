#pragma once

#include <array>
#include <cmath>
#include <utility>
#include <vector>

#include "DSP/Utils/DelayLine.h"
#include "DSP/Utils/DspMath.h"
#include "DSP/Utils/Filters.h"
#include "Diffuser.h"
#include "PitchShifter.h"

namespace aetherfall::dsp
{

/**
    16-line Feedback Delay Network — the tank of ATMOS CORE.

    Per sample, for every line i:
        y_i = read(line_i, length_i + modulation_i)        (cubic interpolation)
        y_i = shimmer crossfade (pitch-shifted read of the same line)
        y_i = late all-pass diffuser_i (y_i)               (echo density grows)
        y_i = HF shelf + LF shelf (frequency-dependent decay)
        y_i = g_i * y_i                                     (decay, per length)
    then the 16 outputs are mixed by a normalised Hadamard matrix (orthogonal,
    i.e. energy preserving) and written back, together with the input.

    Why this works:
      * an orthogonal feedback matrix is lossless, so the decay is set ONLY by
        the per-line gains g_i = 10^(-3 * L_i / (RT60 * fs)): every line loses
        60 dB after RT60 seconds regardless of its length -> smooth decay;
      * the Hadamard matrix mixes every line into every other one, so echo
        density explodes after a few round trips;
      * slowly modulated read positions break up metallic resonances (and add
        the lush chorus character);
      * the shimmer reads the same delay buffer through two granular heads
        (pitch shifter) and blends that into the loop: the pitched energy is
        still scaled by g_i < 1, so the shimmer can never run away.

    All state is double precision (long feedback loops accumulate error).
*/
class FDN16
{
public:
    static constexpr int numLines = 16;
    static constexpr int numShimmerLines = 8;   // lines 0..7 carry shimmer

    /** Targets for one control-rate chunk (all values reached by linear ramps). */
    struct Params
    {
        std::array<double, numLines> lengthSamples {};  // main delay per line
        std::array<double, numLines> gain {};           // per-line decay gain
        std::array<double, numLines> hfShelfGain {};    // HF band gain relative to mid
        std::array<double, numLines> lfShelfGain {};    // LF band gain relative to mid
        double hfCutoffHz = 8000.0;
        double lfCutoffHz = 100.0;
        double modDepthSamples = 0.0;
        double modRateHz = 0.3;
        double lateDiffusion = 0.5;   // all-pass gain inside the loop
        double lateScale = 1.0;       // length scale of the in-loop all-passes
        double shimmer = 0.0;         // 0..1 crossfade towards the shifted reads
        double shimmerBlend = 0.0;    // 0 = interval A, 1 = interval B
        double ratioA = 2.0, ratioB = 1.5;
        double saturation = 0.0;      // in-loop soft saturation (Lo-Fi colour)
        double inputGain = 1.0;       // 0 when frozen
        bool linearInterpolation = false;   // Eco quality: cheaper reads
    };

    void prepare (double sampleRate, double maxLengthSamples)
    {
        sr = sampleRate;
        shimmerWindow = 0.07 * sr;

        // Room for: longest line + modulation + shimmer window + margin.
        // The 16 lines always write together, so they share one write
        // position; each line keeps its own contiguous block of memory (the
        // interpolated reads stay within one or two cache lines).
        tankMaxDelay = (int) std::ceil (maxLengthSamples + 0.02 * sr + shimmerWindow) + 16;
        const int frames = nextPowerOfTwo (std::max (4, tankMaxDelay + 4));
        tankMask = frames - 1;
        tankStride = (size_t) frames + blockSkew;
        tank.assign (tankStride * (size_t) numLines, 0.0);

        // In-loop all-passes: per-line maximum length (as an AllpassDiffuser
        // prepared for it would have), one shared write position.
        int lateFrames = 4;
        for (int i = 0; i < numLines; ++i)
        {
            const int apMax = (int) std::ceil (lateBaseSec[(size_t) i] * maxLateScale * sr) + 4;
            lateMaxDelay[(size_t) i] = apMax + 2;
            lateFrames = std::max (lateFrames, nextPowerOfTwo (std::max (4, lateMaxDelay[(size_t) i] + 4)));
        }
        lateMask = lateFrames - 1;
        lateStride = (size_t) lateFrames + blockSkew;
        late.assign (lateStride * (size_t) numLines, 0.0);

        reset();
    }

    void reset()
    {
        std::fill (tank.begin(), tank.end(), 0.0);
        std::fill (late.begin(), late.end(), 0.0);
        tankWritePos = lateWritePos = 0;
        hfZ.fill (0.0);
        lfZ.fill (0.0);

        for (int i = 0; i < numLines; ++i)
        {
            const double ph = (double) i * 0.6180339887 * twoPi;   // golden-ratio spread
            modRe[(size_t) i] = std::cos (ph);
            modIm[(size_t) i] = std::sin (ph);
        }

        for (int i = 0; i < numShimmerLines; ++i)
        {
            headsA[(size_t) i].setWindow (shimmerWindow);
            headsB[(size_t) i].setWindow (shimmerWindow);
            headsA[(size_t) i].reset ((double) i / numShimmerLines);
            headsB[(size_t) i].reset ((double) i / numShimmerLines + 0.25);
        }

        initialised = false;
    }

    /** Sets new targets; values ramp linearly over `numSamples`. */
    void beginChunk (const Params& p, int numSamples) noexcept
    {
        const double inv = numSamples > 0 ? 1.0 / numSamples : 1.0;

        if (! initialised)
        {
            cur = p;
            initialised = true;
        }

        OnePole<double> designer;
        designer.setCutoff (p.hfCutoffHz, sr);
        hfA = designer.getCoefficient();
        designer.setCutoff (p.lfCutoffHz, sr);
        lfA = designer.getCoefficient();

        for (int i = 0; i < numLines; ++i)
        {
            const auto k = (size_t) i;
            lenStep[k]  = (p.lengthSamples[k] - cur.lengthSamples[k]) * inv;
            gainStep[k] = (p.gain[k]          - cur.gain[k]) * inv;
            hfStep[k]   = (p.hfShelfGain[k]   - cur.hfShelfGain[k]) * inv;
            lfStep[k]   = (p.lfShelfGain[k]   - cur.lfShelfGain[k]) * inv;

            lateDelay[k] = clamp (lateBaseSec[k] * p.lateScale * sr, 1.0, (double) lateMaxDelay[k]);
            lateGain[k]  = clamp ((i & 1) ? -p.lateDiffusion : p.lateDiffusion, -0.95, 0.95);

            // Per-line modulation rate spread (0.62x .. 1.38x) avoids the lines
            // moving in lockstep (which would sound like a single chorus).
            const double w = twoPi * p.modRateHz * modRateSpread[k] / sr;
            rotC[k] = std::cos (w);
            rotS[k] = std::sin (w);

            // Keep the phasors on the unit circle (rounding drift).
            const double mag = std::sqrt (modRe[k] * modRe[k] + modIm[k] * modIm[k]);
            if (mag > 0.0) { modRe[k] /= mag; modIm[k] /= mag; }
        }

        modDepthStep  = (p.modDepthSamples - cur.modDepthSamples) * inv;
        shimmerStep   = (p.shimmer - cur.shimmer) * inv;
        blendStep     = (p.shimmerBlend - cur.shimmerBlend) * inv;
        satStep       = (p.saturation - cur.saturation) * inv;
        inGainStep    = (p.inputGain - cur.inputGain) * inv;

        linear = p.linearInterpolation;
        for (auto& h : headsA) h.setRatio (p.ratioA);
        for (auto& h : headsB) h.setRatio (p.ratioB);
    }

    /** Processes one stereo sample through the tank.

        The lines are processed phase by phase over arrays of 16 (structure
        of arrays) so the per-line arithmetic vectorises; every line still
        performs exactly the operations of the scalar description above, in
        the same order (reads before writes, as in a single delay line). */
    void process (double inL, double inR, double& outL, double& outR) noexcept
    {
        cur.modDepthSamples += modDepthStep;
        cur.shimmer         += shimmerStep;
        cur.shimmerBlend    += blendStep;
        cur.saturation      += satStep;
        cur.inputGain       += inGainStep;

        const double modDepth = cur.modDepthSamples;
        const double shim  = cur.shimmer;
        const double blend = clamp (cur.shimmerBlend, 0.0, 1.0);
        const double sat   = cur.saturation;

        alignas (16) std::array<double, numLines> d, y;

        // --- Ramps, modulation phasors and read positions.
        for (size_t k = 0; k < (size_t) numLines; ++k)
        {
            cur.lengthSamples[k] += lenStep[k];
            cur.gain[k]          += gainStep[k];
            cur.hfShelfGain[k]   += hfStep[k];
            cur.lfShelfGain[k]   += lfStep[k];

            // Rotate the modulation phasor (sin/cos oscillator without trig calls).
            const double re = modRe[k] * rotC[k] - modIm[k] * rotS[k];
            const double im = modRe[k] * rotS[k] + modIm[k] * rotC[k];
            modRe[k] = re;
            modIm[k] = im;

            // Read-before-write: a delay of D samples is tap(D - 1).
            d[k] = cur.lengthSamples[k] + modDepth * (1.0 + im);
        }

        // --- Main reads (linear in Eco quality, 4-point Hermite otherwise).
        if (linear)
            readTankLinear (d, y);
        else
            readTankCubic (d, y);

        // --- Shimmer: lines 0..7 crossfade towards their pitch-shifted reads.
        if (shim > 1.0e-4)
        {
            for (size_t k = 0; k < (size_t) numShimmerLines; ++k)
            {
                double shifted = 0.0;

                if (blend < 0.999)
                {
                    const auto t = headsA[k].next();
                    shifted += (1.0 - blend) * (t.weightA * tankCubic (k, d[k] - 1.0 + t.offsetA)
                                              + t.weightB * tankCubic (k, d[k] - 1.0 + t.offsetB));
                }
                if (blend > 0.001)
                {
                    const auto t = headsB[k].next();
                    shifted += blend * (t.weightA * tankCubic (k, d[k] - 1.0 + t.offsetA)
                                      + t.weightB * tankCubic (k, d[k] - 1.0 + t.offsetB));
                }

                y[k] += shim * (shifted - y[k]);
            }
        }

        // --- Late all-pass diffusers (read, then write the new state).
        lateAllpass (y);

        // --- Frequency-dependent decay (two first-order shelves), saturation, gain.
        for (size_t k = 0; k < (size_t) numLines; ++k)
        {
            double z = hfZ[k];
            z += hfA * (y[k] - z);
            z = flushDenormal (z);
            hfZ[k] = z;
            double v = z + (y[k] - z) * cur.hfShelfGain[k];

            double lo = lfZ[k];
            lo += lfA * (v - lo);
            lo = flushDenormal (lo);
            lfZ[k] = lo;
            v += lo * (cur.lfShelfGain[k] - 1.0);
            y[k] = v;
        }

        if (sat > 1.0e-4)
            for (size_t k = 0; k < (size_t) numLines; ++k)
                y[k] += sat * (softSat (y[k] * 1.5) * (1.0 / 1.5) - y[k]);

        bool anyOutside = false;
        for (size_t k = 0; k < (size_t) numLines; ++k)
        {
            y[k] *= cur.gain[k];
            anyOutside = anyOutside || ! (std::abs (y[k]) <= 2.0);   // also true for NaN / inf
        }

        // Safety: never let a NaN in, and gently bound runaway energy
        // (lanes inside [-2, 2] are untouched by this, as in the scalar code).
        if (anyOutside)
        {
            for (size_t k = 0; k < (size_t) numLines; ++k)
            {
                if (! std::isfinite (y[k]))
                    y[k] = 0.0;
                else if (std::abs (y[k]) > 2.0)
                    y[k] = std::copysign (2.0 + fastTanh (std::abs (y[k]) - 2.0), y[k]);
            }
        }

        // Output taps: two orthogonal +-1 patterns (Hadamard rows) -> L/R decorrelated.
        double l = 0.0, r = 0.0;
        mixOutput (y, l, r, std::make_index_sequence<numLines> {});
        outL = l * 0.25;
        outR = r * 0.25;

        hadamard16 (y);

        // Inject the input: L into even lines, R into odd lines, with signs.
        const double gl = inL * cur.inputGain * inputScale;
        const double gr = inR * cur.inputGain * inputScale;
        writeTank (y, gl, gr, std::make_index_sequence<numLines> {});
    }

    /** Base lengths (seconds) of the 16 lines at Size = 1. */
    static constexpr std::array<double, numLines> baseLengthSec {
        0.0503, 0.0571, 0.0637, 0.0719, 0.0811, 0.0907, 0.1013, 0.1129,
        0.1259, 0.1409, 0.1567, 0.1747, 0.1949, 0.2179, 0.2437, 0.2741
    };

    /** In-loop all-pass lengths (seconds at scale 1), mutually irregular. */
    static constexpr std::array<double, numLines> lateBaseSec {
        0.00431, 0.00557, 0.00673, 0.00797, 0.00911, 0.01039, 0.00463, 0.00601,
        0.00719, 0.00853, 0.00977, 0.01103, 0.00503, 0.00641, 0.00751, 0.00887
    };

    /** Largest scale accepted by Params::lateScale. */
    static constexpr double maxLateScale = 1.7;

    double getShimmerWindow() const noexcept { return shimmerWindow; }

private:
    /** Sample of line k at (wrapped) position `index`; tap(i) of a line is
        position writePos - 1 - i. */
    double tankAt (int index, size_t k) const noexcept
    {
        return tank[k * tankStride + (size_t) (index & tankMask)];
    }

    /** DelayLine::tapCubic of line k. */
    double tankCubic (size_t k, double dd) const noexcept
    {
        dd = clamp (dd, 1.0, (double) tankMaxDelay - 2.0);
        const int i = (int) dd;
        const double f = dd - (double) i;
        const int base = tankWritePos - 1 - i;   // tap (i); tap (i + j) is base - j
        return interp::hermite (tankAt (base + 1, k), tankAt (base, k), tankAt (base - 1, k), tankAt (base - 2, k), f);
    }

    /** tapCubic (d[k] - 1) for every line: positions and fractions in one
        pass, the four reads per line, then the interpolation in one pass. */
    void readTankCubic (const std::array<double, numLines>& d, std::array<double, numLines>& y) const noexcept
    {
        alignas (16) std::array<double, numLines> f, ym1, y0, y1, y2;
        alignas (16) std::array<int, numLines> base;
        const double hi = (double) tankMaxDelay - 2.0;

        for (size_t k = 0; k < (size_t) numLines; ++k)
        {
            const double dd = clamp (d[k] - 1.0, 1.0, hi);
            const int i = (int) dd;
            f[k] = dd - (double) i;
            base[k] = tankWritePos - 1 - i;
        }

        for (size_t k = 0; k < (size_t) numLines; ++k)
        {
            ym1[k] = tankAt (base[k] + 1, k);
            y0[k]  = tankAt (base[k], k);
            y1[k]  = tankAt (base[k] - 1, k);
            y2[k]  = tankAt (base[k] - 2, k);
        }

        for (size_t k = 0; k < (size_t) numLines; ++k)
            y[k] = interp::hermite (ym1[k], y0[k], y1[k], y2[k], f[k]);
    }

    /** tapLinear (d[k] - 1) for every line (Eco quality). */
    void readTankLinear (const std::array<double, numLines>& d, std::array<double, numLines>& y) const noexcept
    {
        alignas (16) std::array<double, numLines> f, y0, y1;
        alignas (16) std::array<int, numLines> base;
        const double hi = (double) tankMaxDelay;

        for (size_t k = 0; k < (size_t) numLines; ++k)
        {
            const double dd = clamp (d[k] - 1.0, 0.0, hi);
            const int i = (int) dd;
            f[k] = dd - (double) i;
            base[k] = tankWritePos - 1 - i;
        }

        for (size_t k = 0; k < (size_t) numLines; ++k)
        {
            y0[k] = tankAt (base[k], k);
            y1[k] = tankAt (base[k] - 1, k);
        }

        for (size_t k = 0; k < (size_t) numLines; ++k)
            y[k] = interp::linear (y0[k], y1[k], f[k]);
    }

    /** The 16 AllpassDiffuser::process calls of one sample, phase by phase. */
    void lateAllpass (std::array<double, numLines>& y) noexcept
    {
        alignas (16) std::array<double, numLines> f, a0, a1, w;
        alignas (16) std::array<int, numLines> base;

        for (size_t k = 0; k < (size_t) numLines; ++k)
        {
            const double dd = clamp (lateDelay[k] - 1.0, 0.0, (double) lateMaxDelay[k]);
            const int i = (int) dd;
            f[k] = dd - (double) i;
            base[k] = lateWritePos - 1 - i;
        }

        for (size_t k = 0; k < (size_t) numLines; ++k)
        {
            a0[k] = late[k * lateStride + (size_t) (base[k] & lateMask)];
            a1[k] = late[k * lateStride + (size_t) ((base[k] - 1) & lateMask)];
        }

        double* slot = late.data() + (size_t) lateWritePos;
        for (size_t k = 0; k < (size_t) numLines; ++k)
        {
            const double delayed = interp::linear (a0[k], a1[k], f[k]);
            w[k] = y[k] - lateGain[k] * delayed;
            slot[k * lateStride] = flushDenormal (w[k]);
            y[k] = lateGain[k] * w[k] + delayed;
        }
        lateWritePos = (lateWritePos + 1) & lateMask;
    }

    /** Output taps with compile-time +-1 signs (the multiplications fold away). */
    template <size_t... I>
    static void mixOutput (const std::array<double, numLines>& v, double& l, double& r, std::index_sequence<I...>) noexcept
    {
        ((l += tapSignL[I] * v[I], r += tapSignR[I] * v[I]), ...);
    }

    /** Writes the mixed lines back, with the input injected (compile-time signs). */
    template <size_t... I>
    void writeTank (const std::array<double, numLines>& v, double gl, double gr, std::index_sequence<I...>) noexcept
    {
        double* slot = tank.data() + (size_t) tankWritePos;
        ((slot[I * tankStride] = flushDenormal (v[I] + inSign[I] * ((I & 1) ? gr : gl))), ...);
        tankWritePos = (tankWritePos + 1) & tankMask;
    }

    /** One butterfly stage of the Walsh-Hadamard transform. `len` is a
        compile-time constant so the 8 butterflies unroll with fixed indices
        (the nested runtime loops cost more than the additions themselves). */
    template <int len>
    static void hadamardStage (std::array<double, numLines>& x) noexcept
    {
        for (int b = 0; b < numLines / 2; ++b)
        {
            const int j = (b / len) * (2 * len) + (b % len);
            const double a = x[(size_t) j], c = x[(size_t) (j + len)];
            x[(size_t) j] = a + c;
            x[(size_t) (j + len)] = a - c;
        }
    }

    /** In-place fast Walsh-Hadamard transform, normalised (orthogonal). */
    static void hadamard16 (std::array<double, numLines>& x) noexcept
    {
        hadamardStage<1> (x);
        hadamardStage<2> (x);
        hadamardStage<4> (x);
        hadamardStage<8> (x);

        for (auto& s : x)
            s *= 0.25;   // 1 / sqrt(16)
    }

    static constexpr std::array<double, numLines> modRateSpread {
        0.62, 1.31, 0.87, 1.14, 0.71, 1.38, 0.95, 1.07,
        0.79, 1.22, 0.66, 1.01, 1.27, 0.83, 1.18, 0.91
    };

    static constexpr std::array<double, numLines> tapSignL {
        1, -1,  1, -1, -1,  1, -1,  1,  1, -1,  1, -1, -1,  1, -1,  1 };   // Hadamard row 5
    static constexpr std::array<double, numLines> tapSignR {
        1,  1, -1, -1,  1,  1, -1, -1, -1, -1,  1,  1, -1, -1,  1,  1 };   // Hadamard row 10
    static constexpr std::array<double, numLines> inSign {
        1,  1, -1,  1,  1, -1,  1, -1, -1,  1,  1,  1, -1, -1,  1, -1 };

    static constexpr double inputScale = 0.3535533906; // 1 / sqrt(8): 8 lines per channel

    // Power-of-two blocks would put the same position of every line in the
    // same cache set (16 lines > 8 ways): skew each block by one cache line.
    static constexpr size_t blockSkew = 8;

    std::vector<double> tank;                 // 16 main delay lines, one block each
    std::vector<double> late;                 // 16 in-loop all-pass lines, one block each
    size_t tankStride = 0, lateStride = 0;
    int tankMask = 0, tankWritePos = 0, tankMaxDelay = 0;
    int lateMask = 0, lateWritePos = 0;
    std::array<int, numLines> lateMaxDelay {};
    alignas (16) std::array<double, numLines> lateDelay {}, lateGain {};
    alignas (16) std::array<double, numLines> hfZ {}, lfZ {};
    double hfA = 1.0, lfA = 1.0;
    std::array<GranularHeads<double>, numShimmerLines> headsA, headsB;

    alignas (16) std::array<double, numLines> modRe {}, modIm {}, rotC {}, rotS {};
    alignas (16) std::array<double, numLines> lenStep {}, gainStep {}, hfStep {}, lfStep {};
    double modDepthStep = 0.0, shimmerStep = 0.0, blendStep = 0.0, satStep = 0.0, inGainStep = 0.0;

    Params cur;
    bool initialised = false, linear = false;
    double sr = 48000.0;
    double shimmerWindow = 3360.0;
};

} // namespace aetherfall::dsp
