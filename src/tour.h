// How each image is toured: the pan speed and its cadence on the display, and how much of
// the planned path is travelled (the tour mode). Shared by the wallpaper and the settings
// window, so the settings window's estimates match what the wallpaper does.
#pragma once
#include <map>

#include "config.h"
#include "planner.h"

constexpr double kMinSpeed = 1.0;     // px/s
constexpr double kMaxSpeed = 2000.0;  // px/s

// The view moves `step` whole pixels every `n`-th display refresh: `speed` px/s at `fps`
// frames per second. Whole-pixel steps keep the picture exactly sharp at any speed.
struct Cadence {
    int step = 1;
    int n = 1;
    double speed = 0;
    double fps = 0;
};
// A cadence near the requested speed (within 15% when possible), preferring the highest
// frame rate, i.e. the smoothest motion. atLeast: never noticeably slower than asked.
Cadence ChooseCadence(double refreshHz, double speed, bool atLeast = false);
// Refresh rate of the display, from DWM (falls back to the display mode, then 60 Hz).
double DisplayRefreshHz();

struct Tour {
    PanPath path;
    double speed = 0;    // requested speed for this image, px/s (time mode "faster" raises it)
    bool atLeast = false; // the speed is a minimum (pass to ChooseCadence)
    double span = 0;     // distance travelled along the path, px (<= path.Length())
    double seconds = 0;  // estimated time on screen at refreshHz, including the minimum hold
};

// Paths already built for one image, by rows (0 = auto), so changing only the speed or the
// time does not plan again. Valid for one set of view size, overlap and skip_empty.
struct TourMemo {
    int viewW = 0, viewH = 0;
    double overlap = -1;
    bool skipEmpty = false;
    std::map<int, PanPath> paths;
};

// Plans the tour of one image. base: image, view and validity map (its rows, overlap and
// skipEmpty are taken from cfg). memo (optional) caches paths between calls.
void PlanTour(const Config& cfg, const PlanParams& base, double refreshHz, Tour* out, TourMemo* memo = nullptr);
