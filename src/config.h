// User settings (config.ini) and persisted playback state (state.ini), both in AppDataDir().
#pragma once
#include <string>
#include <vector>

// How much of each image is shown (key "tour").
enum class TourMode {
    Full,    // "full": enough passes to show every part of the image
    Passes,  // "passes": exactly `rows` passes, spread evenly over the image
    Time,    // "time": each image takes at most minutesPerImage, see TimeFit
};
// How a "time" tour fits an image that would take longer (key "time_fit").
enum class TimeFit {
    Passes,  // "passes": fewer passes, further apart, at the normal speed
    Speed,   // "speed": every part of the image, panned faster
    Cut,     // "cut": the normal tour, moving on to the next image when the time is up
};

struct Config {
    std::wstring imagesDir;      // source images (TIFF, PNG, JPEG, ...)
    std::wstring cacheDir;       // decoded tile caches (.tbc), ~3 bytes per image pixel
    // Pan speed in pixels per second (key "speed"; older files: "fps"). The view moves whole
    // pixels on a fixed beat of display refreshes, so the speed shown on screen is the
    // nearest that cadence allows (see ChooseCadence in tour.h).
    double speed = 30.0;
    TourMode tour = TourMode::Full;
    int rows = 8;                // passes per image when tour = passes
    double minutesPerImage = 60; // tour = time
    TimeFit timeFit = TimeFit::Passes;
    double overlap = 0.10;       // fraction of the screen height shared by neighbouring passes
    bool shuffle = false;        // play the images in random order instead of by name
    bool randomStart = false;    // start each new image at a random point of its tour
    double minSecondsPerImage = 120; // images with a short tour (or none) stay at least this long
    std::vector<std::wstring> disabledImages; // file names left out of the rotation
    bool pauseOnBattery = false; // hold the pan while running on battery power
    bool skipEmpty = true;       // trim passes to the part of the image that has content
    double fadeSeconds = 3.0;    // crossfade between images (0 = cut)
    // Overview: every overviewEveryPasses passes the pan eases to rest mid-row, zooms out by
    // overviewZoom to show the passes just toured, holds, zooms back in to the same pixel and
    // carries on. overview = false leaves the pan exactly as without the feature.
    bool overview = true;            // key "overview"
    int overviewEveryPasses = 4;     // 1-64
    double overviewZoom = 4;         // how far to zoom out, 1.5-64 (any decimal; less where it does not fit)
    // Every overviewWholeEvery-th overview shows the whole image instead: its largest rectangle
    // free of the ragged black margins, fitted to the screen with black bars (0 = never, 1-64).
    int overviewWholeEvery = 0;      // key "overview_whole_every"
    double overviewZoomSeconds = 6;  // each zoom, out and back in (1-60)
    double overviewHoldSeconds = 8;  // still of the wide view (0-600)
    bool pauseWhenLocked = true; // stop the pan while the session is locked or the display is off
    bool pauseWhenFullscreen = true; // stop drawing (not the clock) while a fullscreen app runs
    int ingestThreads = 0;       // decoder threads for new images; 0 = half the logical CPUs
    bool downloadImages = true;  // download NASA's Roman first images into imagesDir when missing
    bool keepDownloads = false;  // keep downloaded TIFFs after preparing them (else deleted: ~18 GB)
};

std::wstring ConfigPath();
// Loads config.ini, writing a commented default file first if none exists.
Config LoadConfig();
void WriteDefaultConfig(const std::wstring& path);
// Writes every setting into config.ini (other keys and comments in the file are kept).
bool SaveConfig(const Config& c);
bool IsImageEnabled(const Config& c, const std::wstring& fileName);

struct PlayState {
    std::wstring image;  // file name of the current source image
    double distance = 0; // position along that image's path, in pixels
    double traveled = -1; // distance travelled on this image's tour (-1 = not saved: = distance)
};
PlayState LoadState();
void SaveState(const PlayState& s);
