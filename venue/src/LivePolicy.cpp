// anchorbolt start: the live view's policy (mode, step ladder, crop).
#include "LivePolicy.h"

using namespace std;
using namespace tc;

namespace startimpl {

// A frame width as the log says it: what the app sends for `want` (it never
// scales up, so the window's px width, nativePx, at most; "native" then),
// or "<= want" while the window's size is not known (nativePx 0).
string liveWidthText(int want, int nativePx) {
    if (nativePx <= 0) return "<= " + to_string(want) + " px";
    int w = min(want, nativePx);
    return to_string(w) + (w == nativePx ? " px native" : " px");
}

namespace livecrop {

Shot parse(const Json& out) {
    Shot s;
    auto bytes = [](const Json& j) {
        if (!j.contains("data") || !j["data"].is_string()) return string();
        return b64decodeAs<string>(j["data"].get_ref<const string&>());
    };
    auto px = [](const Json& j, const char* key) {
        return (int)std::clamp(jsafe::num(j, key, 0), 0.0, 100000.0);
    };
    s.jpg = bytes(out);
    s.sourceWidth = px(out, "sourceWidth");
    s.sourceHeight = px(out, "sourceHeight");
    s.dpiScale = std::clamp(jsafe::num(out, "dpiScale", 0), 0.0, 16.0);
    const Json& c = jsafe::object(out, "crop");
    if (c.empty()) return s;
    s.hasCrop = true;
    s.x = px(c, "x");
    s.y = px(c, "y");
    s.w = px(c, "width");
    s.h = px(c, "height");
    s.cropSourceWidth = px(c, "sourceWidth");
    s.cropSourceHeight = px(c, "sourceHeight");
    if (s.cropSourceWidth == 0) s.cropSourceWidth = s.sourceWidth;
    if (s.cropSourceHeight == 0) s.cropSourceHeight = s.sourceHeight;
    if (s.dpiScale == 0) s.dpiScale = std::clamp(jsafe::num(c, "dpiScale", 0), 0.0, 16.0);
    if (s.w > 0 && s.h > 0) s.cropJpg = bytes(c);
    return s;
}

// The crop to ask for, in window points [x, y, w, h]: a square of kSidePx
// image px (kSidePx / dpi points) centred on the focus (fx, fy: 0-1 of the
// window) and shifted to stay inside the window. A window smaller than the
// square starts it at 0; the app clips the rest.
//
// The app turns points into px as floor(x * dpi) .. ceil((x + w) * dpi)
// (fractional edges round outward), so the origin goes on a whole px: else
// the crop comes back kSidePx + 1 wide. Where p / dpi * dpi is not exactly p
// again (dpi 1.25, 1.5, ...), the rect is inset a quarter px on each side so
// the same rounding still lands on p .. p + kSidePx.
array<double, 4> rect(double fx, double fy, double winW, double winH, double dpi) {
    const double d = dpi > 0 ? dpi : 1.0;
    auto place = [d](double f, double size) {   // the origin in whole px
        double sizePx = std::round(size * d);
        double v = std::round(std::clamp(f, 0.0, 1.0) * sizePx - kSidePx / 2.0);
        return std::clamp(v, 0.0, max(0.0, sizePx - kSidePx));
    };
    const double px = place(fx, winW), py = place(fy, winH);
    auto exact = [d](double p, double pt, double len) {
        return std::floor(pt * d) == p && std::ceil((pt + len) * d) == p + kSidePx;
    };
    const double side = kSidePx / d;
    if (exact(px, px / d, side) && exact(py, py / d, side)) return {px / d, py / d, side, side};
    const double in = (kSidePx - 0.5) / d;
    return {(px + 0.25) / d, (py + 0.25) / d, in, in};
}

}  // namespace livecrop

} // namespace startimpl
