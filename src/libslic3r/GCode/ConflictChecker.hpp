#ifndef slic3r_ConflictChecker_hpp_
#define slic3r_ConflictChecker_hpp_

#include "../Utils.hpp"
#include "../Model.hpp"
#include "../Print.hpp"
#include "../Layer.hpp"

#include <deque>
#include <queue>
#include <vector>
#include <optional>

namespace Slic3r {

struct LineWithID
{
    Line          _line;
    const void *  _id;
    ExtrusionRole _role;
    float         _width; // mm

    LineWithID(const Line &line, const void* id, ExtrusionRole role, float width = 0.f)
        : _line(line), _id(id), _role(role), _width(width) {}
};

using LineWithIDs = std::vector<LineWithID>;

struct ExtrusionLayer
{
    ExtrusionPaths paths;
    const Layer *  layer;
    float          bottom_z;
    float          height;
};

enum class ExtrusionLayersType { INFILL, PERIMETERS, SUPPORT, WIPE_TOWER };

struct ExtrusionLayers : public std::vector<ExtrusionLayer>
{
    ExtrusionLayersType type;
};

struct ObjectExtrusions
{
    ExtrusionLayers perimeters;
    ExtrusionLayers support;

    ObjectExtrusions()
    {
        perimeters.type = ExtrusionLayersType::PERIMETERS;
        support.type    = ExtrusionLayersType::SUPPORT;
    }
};

class LinesBucket
{
public:
    float    _curBottomZ = 0.0;
    unsigned _curPileIdx = 0;

    const ExtrusionLayers &_piles;
    const void*     _id;
    Point           _offset;

public:
    LinesBucket(const ExtrusionLayers &paths, const void* id, Point offset)
        : _curBottomZ(paths.empty() ? 0.f : paths.front().bottom_z), _piles(paths), _id(id), _offset(offset) {}
    LinesBucket(LinesBucket &&) = default;

    std::pair<int, int> range_at(size_t idx) const
    {
        auto begin = std::lower_bound(_piles.begin(), _piles.end(), _piles[idx], [](const ExtrusionLayer &l, const ExtrusionLayer &r) { return l.bottom_z < r.bottom_z; });
        auto end = std::upper_bound(_piles.begin(), _piles.end(), _piles[idx], [](const ExtrusionLayer &l, const ExtrusionLayer &r) { return l.bottom_z < r.bottom_z; });
        return std::make_pair<int, int>(std::distance(_piles.begin(), begin), std::distance(_piles.begin(), end));
    }
    bool valid() const { return _curPileIdx < _piles.size(); }
    void raise()
    {
        if (!valid()) { return; }
        auto [b, e] = range_at(_curPileIdx);
        _curPileIdx += (e - b);
        _curBottomZ = _curPileIdx == _piles.size() ? _piles.back().bottom_z : _piles[_curPileIdx].bottom_z;
    }
    float curBottomZ() const { return _curBottomZ; }
    void append_lines_at(float bottom_z, LineWithIDs &lines) const
    {
        // A taller layer can still be printing when another bucket advances.
        // Never compare the next (future) layer with the current one.
        size_t idx = _curPileIdx;
        if (!valid() || _curBottomZ > bottom_z + EPSILON) {
            if (idx == 0)
                return;
            --idx;
        }
        auto [b, e] = range_at(idx);
        for (int i = b; i < e; ++i) {
            if (_piles[i].bottom_z + _piles[i].height <= bottom_z + EPSILON)
                continue;
            for (const ExtrusionPath &path : _piles[i].paths) {
                if (path.is_force_no_extrusion() || (is_support(path.role()) && path.mm3_per_mm <= 0.))
                    continue;
                const Points &points = path.polyline.points;
                for (size_t j = 1; j < points.size(); ++j)
                    if (points[j - 1] != points[j])
                        lines.emplace_back(Line(points[j - 1] + _offset, points[j] + _offset), _id, path.role(), path.width);
            }
        }
    }

    friend bool operator>(const LinesBucket &left, const LinesBucket &right) { return left._curBottomZ > right._curBottomZ; }
    friend bool operator<(const LinesBucket &left, const LinesBucket &right) { return left._curBottomZ < right._curBottomZ; }
    friend bool operator==(const LinesBucket &left, const LinesBucket &right) { return left._curBottomZ == right._curBottomZ; }
};

struct LinesBucketPtrComp
{
    bool operator()(const LinesBucket *left, const LinesBucket *right) { return *left > *right; }
};

class LinesBucketQueue
{
public:
    std::deque<LinesBucket>                                                            line_buckets;
    std::priority_queue<LinesBucket *, std::vector<LinesBucket *>, LinesBucketPtrComp> line_bucket_ptr_queue;

public:
    // The layers are shared by all placements and must outlive the queue.
    void        emplace_back_bucket(const ExtrusionLayers &els, const void *objPtr, Point offset);
    void        emplace_back_bucket(ExtrusionLayers &&, const void *, Point) = delete;
    bool        valid() const { return line_bucket_ptr_queue.empty() == false; }
    float       getCurrBottomZ();
    LineWithIDs getCurLines() const;
};

void getExtrusionPathsFromEntity(const ExtrusionEntityCollection *entity, ExtrusionPaths &paths);

ExtrusionLayers getExtrusionPathsFromLayer(const LayerRegionPtrs layerRegionPtrs);

ExtrusionLayer getExtrusionPathsFromSupportLayer(SupportLayer *supportLayer);

ObjectExtrusions getAllLayersExtrusionPathsFromObject(PrintObject *obj);

struct ConflictComputeResult
{
    const void* _obj1;
    const void* _obj2;

    ConflictComputeResult(const void* o1, const void* o2) : _obj1(o1), _obj2(o2) {}
    ConflictComputeResult() = default;
};

using ConflictComputeOpt = std::optional<ConflictComputeResult>;

//struct ToolpathOutsideResult
//{
//    const void* _obj; // Object pointer that causes out-of-bounds
//
//    ToolpathOutsideResult(const void* o) : _obj(o) {}
//    ToolpathOutsideResult() = default;
//};
//using ToolpathOutsideResultOpt = std::optional<ToolpathOutsideResult>;

using ConflictObjName = std::optional<std::pair<std::string, std::string>>;

struct ConflictChecker
{
    static ConflictResultOpt  find_inter_of_lines_in_diff_objs(PrintObjectPtrs objs, std::optional<const FakeWipeTower *> wtdptr);
    static ConflictComputeOpt find_inter_of_lines(const LineWithIDs &lines);
    static ConflictComputeOpt line_intersect(const LineWithID &l1, const LineWithID &l2);
    static ToolpathOutsideResultOpt find_toolpath_outside(const PrintObjectPtrs& objs, const Polygons& bed_poly);
};



} // namespace Slic3r

#endif
