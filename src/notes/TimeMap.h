#pragma once
// =====================================================================================
//  PiecewiseMap: a monotonic piecewise-linear map y = f(x) (JUCE-free, message thread).
//
//  Used for
//   * timing edits (D1): out time (what the DAW timeline plays) -> source time (where that audio
//     sits in the AudioStore). NoteSession::timingMap() builds it from the notes' timing edits.
//   * warping material (B5 tempo changes): old seconds -> new seconds.
//   * tempo maps (B5): seconds -> quarter notes (ppq).
//  Anchors are strictly increasing in x AND y. Outside the anchors the map continues with
//  slopeLo / slopeHi (1 = identity offset). An empty map is the identity.
// =====================================================================================
#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

namespace polytune::notes {

struct PiecewiseMap
{
    std::vector<double> x, y;
    double slopeLo = 1.0, slopeHi = 1.0;

    bool empty() const noexcept { return x.empty(); }
    size_t size() const noexcept { return x.size(); }
    void clear() { x.clear(); y.clear(); slopeLo = slopeHi = 1.0; }

    // Appends an anchor; ignored (false) unless it is strictly after the last one in x and y.
    bool add (double ax, double ay)
    {
        if (! std::isfinite (ax) || ! std::isfinite (ay)) return false;
        if (! x.empty() && (ax <= x.back() || ay <= y.back())) return false;
        x.push_back (ax); y.push_back (ay);
        return true;
    }

    double map (double t) const noexcept { return eval (x, y, slopeLo, slopeHi, t); }
    double inverse (double v) const noexcept
    {
        return eval (y, x, slopeLo > 0.0 ? 1.0 / slopeLo : 1.0, slopeHi > 0.0 ? 1.0 / slopeHi : 1.0, v);
    }
    // dy/dx at t (the local rate)
    double slopeAt (double t) const noexcept
    {
        if (x.empty()) return 1.0;
        if (t < x.front()) return slopeLo;
        if (t >= x.back()) return slopeHi;
        const size_t k = segment (x, t);
        return (y[k + 1] - y[k]) / (x[k + 1] - x[k]);
    }
    // true if every anchor is within eps of y = x (and the outer slopes are 1)
    bool isIdentity (double eps = 1.0e-9) const noexcept
    {
        if (slopeLo != 1.0 || slopeHi != 1.0) return x.empty();
        for (size_t i = 0; i < x.size(); ++i) if (std::fabs (x[i] - y[i]) > eps) return false;
        return true;
    }

private:
    static size_t segment (const std::vector<double>& xs, double t) noexcept
    {
        size_t k = (size_t) (std::upper_bound (xs.begin(), xs.end(), t) - xs.begin());
        k = k == 0 ? 0 : k - 1;
        if (k + 1 >= xs.size()) k = xs.size() - 2;
        return k;
    }
    static double eval (const std::vector<double>& xs, const std::vector<double>& ys, double lo, double hi, double t) noexcept
    {
        if (xs.empty()) return t;
        if (t <= xs.front()) return ys.front() + (t - xs.front()) * lo;
        if (t >= xs.back()) return ys.back() + (t - xs.back()) * hi;
        const size_t k = segment (xs, t);
        const double f = (t - xs[k]) / (xs[k + 1] - xs[k]);
        return ys[k] + f * (ys[k + 1] - ys[k]);
    }
};

} // namespace polytune::notes
