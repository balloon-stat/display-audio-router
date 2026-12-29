#pragma once

namespace dar {

struct Rect {
    long left = 0;
    long top = 0;
    long right = 0;
    long bottom = 0;

    long width() const { return right - left; }
    long height() const { return bottom - top; }
};

struct AudibleWindow {
    Rect bounds;
    bool focused = false;
};

}  // namespace dar
