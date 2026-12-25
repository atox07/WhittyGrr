#pragma once
#include <algorithm>
#include <cmath>
#include <vector>
namespace grr {
struct Frame { float l = 0, r = 0; };
using Audio = std::vector<Frame>;
struct Params { double limit = 1./6, from = .25, to = .45, lead = .5, fade = .2, gain = 1.0, floor = .15; };

inline Audio resample(const float* st, int frames, double step) {
    Audio out;
    for (double p = 0; frames > 1 && p < frames - 1; p += step) {
        const int i = int(p); const float f = float(p - i);
        out.push_back({st[2*i] + f*(st[2*i+2]-st[2*i]), st[2*i+1] + f*(st[2*i+3]-st[2*i+1])});
    }
    return out;
}
// WSOLA: changes duration, keeps pitch; transient/noise are not separated.
inline Audio stretch(const Audio& in, int length, int rate) {
    Audio out(size_t(std::max(0, length)));
    const int n = int(in.size()), hop = std::max(8, std::min(int(rate*.015), n/4)), win = 2*hop;
    if (n < win || length <= 0) { for (int i = 0; i < length && n; ++i) out[i] = in[i % n]; return out; }
    const int seek = std::min(int(rate*.008), n/4);
    auto mono = [&](int i) { return in[i].l + in[i].r; };
    int prev = 0;
    for (int t = 0; t < length; t += hop) {
        int at = 0;
        if (t) {
            const int nominal = int(double(t) / length * (n - win)), natural = std::min(prev + hop, n - hop);
            double best = -1e30;
            for (int c = std::max(0, nominal-seek); c <= std::min(n-win, nominal+seek); ++c) {
                double xy = 0, yy = 1e-9;
                for (int i = 0; i < hop; i += 2) { xy += mono(c+i)*mono(natural+i); yy += mono(c+i)*mono(c+i); }
                const double score = xy / std::sqrt(yy);
                if (score > best) { best = score; at = c; }
            }
        }
        const int from = t ? std::min(prev + hop, n - hop) : 0;
        for (int i = 0; i < hop && t+i < length; ++i) {
            const float w = float(i) / hop; // splice previous continuation into new grain
            const Frame a = in[from+i], b = in[at+i];
            out[t+i] = {a.l*(1-w) + b.l*w, a.r*(1-w) + b.r*w};
        }
        prev = at;
    }
    return out;
}
// Body of exactly `length` frames: attack intact, only [from,to] is stretched.
inline Audio body(const Audio& s, int length, int rate, const Params& p) {
    const int n = int(s.size());
    int a = int(n*p.from), b = std::max(a + 16, int(n*p.to));
    b = std::min(b, n);
    const int rest = n - b, mid = length - a - rest;
    if (mid < 16) { // slice longer than the note: keep start and end
        Audio out(s.begin(), s.begin() + std::min(n, length));
        out.resize(size_t(length)); return out;
    }
    Audio out(s.begin(), s.begin() + a);
    const Audio m = stretch(Audio(s.begin()+a, s.begin()+b), mid, rate);
    out.insert(out.end(), m.begin(), m.end());
    out.insert(out.end(), s.begin()+b, s.end());
    return out;
}
// Overlays the grr so that it ends on the last frame of the note.
inline void addGrr(Audio& note, const Audio& g, int keepAttack, int rate, const Params& p) {
    const int length = int(note.size()), gn = int(g.size());
    const int use = std::min({gn, int(p.lead*rate), std::max(0, length - keepAttack)});
    if (use <= 0) return;
    const int fade = std::max(1, std::min(int(p.fade*rate), use*2/3));
    for (int i = 0; i < use; ++i) {
        const double x = std::min(1.0, double(i) / fade) * 1.5707963;
        const float in = float(std::sin(x) * p.gain), keep = float(p.floor + (1-p.floor)*std::cos(x));
        Frame& d = note[length-use+i]; const Frame q = g[gn-use+i];
        d = {d.l*keep + q.l*in, d.r*keep + q.r*in};
    }
}
inline void declick(Audio& a, int rate) {
    const int n = std::min(int(a.size()), rate/200);
    for (int i = 0; i < n; ++i) { auto& f = a[a.size()-1-i]; f.l *= float(i)/n; f.r *= float(i)/n; }
}
inline Audio renderNote(const Audio& s, const Audio& g, int length, int rate, const Params& p) {
    if (length <= int(p.limit*rate) + rate/200) return s; // short note: untouched sample
    Audio out = body(s, length, rate, p);
    addGrr(out, g, int(s.size()*p.from), rate, p);
    declick(out, rate);
    return out;
}
}
