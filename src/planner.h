// Pan path planning: a serpentine route of horizontal passes that shows the image at
// 1 image pixel per screen pixel without ever putting any of the empty (black) mosaic
// margin on screen. Every waypoint has integer coordinates and every segment is
// horizontal or vertical, so stepping 1 unit of distance moves the view exactly 1 pixel.
#pragma once
#include <cstdint>
#include <vector>

struct PlanParams {
    int imageW = 0, imageH = 0;
    int viewW = 0, viewH = 0;
    const uint8_t* map = nullptr;  // validity map (255 = image data); null = all valid
    int mapW = 0, mapH = 0, mapBlock = 32;
    int rows = 0;            // 0 = auto (cover all usable area)
    double overlap = 0.10;   // fraction of viewH shared between neighbouring passes
    bool skipEmpty = true;   // honour the validity map
};

class PanPath {
public:
    void Build(const PlanParams& p);
    double Length() const { return cum_.empty() ? 0 : cum_.back(); }
    // Integer view offset (image pixel at the screen's top-left) after distance s.
    void AtPixel(double s, int* x, int* y) const;
    // True if a jump (cut between two separate areas of the image) lies in (s0, s1].
    bool CrossesJump(double s0, double s1) const;
    int Passes() const { return passes_; }
    // Share of the usable area (blocks fully inside the image data) that the passes show.
    double Coverage() const { return coverage_; }
    bool Clean() const { return clean_; }  // false = no position avoids the margin; best effort

private:
    struct Point { int x, y; bool jump; };  // jump: arrive here by a cut, not by panning
    std::vector<Point> pts_;
    std::vector<double> cum_;
    int passes_ = 0;
    double coverage_ = 0;
    bool clean_ = true;
    size_t Segment(double s) const;
};
