#include "../libslic3r.h"
#include "../Model.hpp"
#include "../ModelObject.hpp"
#include "../ModelVolume.hpp"
#include "../TriangleMesh.hpp"
#include "libslic3r/Thread.hpp"

#ifdef WIN32
#include <windows.h>
#endif //WIN32
#include "STEP.hpp"

#include <string>
#include <algorithm>
#include <map>
#include <boost/nowide/cstdio.hpp>
#include <boost/nowide/iostream.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/log/trivial.hpp>

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

#ifdef _WIN32
#define DIR_SEPARATOR '\\'
#else
#define DIR_SEPARATOR '/'
#endif

#include "STEPCAFControl_Reader.hxx"
#include "BRepMesh_IncrementalMesh.hxx"
#include "Interface_Static.hxx"
#include "XCAFDoc_DocumentTool.hxx"
#include "XCAFDoc_ShapeTool.hxx"
#include "XCAFApp_Application.hxx"
#include "TopoDS_Solid.hxx"
#include "TopoDS_Shell.hxx"
#include "TopoDS_Compound.hxx"
#include "TopoDS_Builder.hxx"
#include "TopoDS.hxx"
#include "TDataStd_Name.hxx"
#include "TCollection_AsciiString.hxx"
#include "BRepBuilderAPI_Transform.hxx"
#include "TopExp_Explorer.hxx"
#include "TopExp_Explorer.hxx"
#include "BRep_Tool.hxx"
#include "BRepTools.hxx"
#include <IMeshTools_Parameters.hxx>


namespace Slic3r {

namespace {
constexpr size_t MaxStepAssemblyNodes = 100000u;
constexpr size_t MaxStepAssemblyDepth = 256u;
constexpr size_t MaxStepNamedSolids   = 100000u;

struct StepTraversalState
{
    size_t visited_nodes{0};
    bool   limit_reached{false};
    bool   cancelled{false};
};

static bool step_traversal_enter(StepTraversalState &state, size_t depth,
                                 const std::atomic<bool> *cancel_requested)
{
    if (cancel_requested != nullptr && cancel_requested->load()) {
        state.cancelled = true;
        return false;
    }
    if (depth > MaxStepAssemblyDepth || state.visited_nodes >= MaxStepAssemblyNodes) {
        state.limit_reached = true;
        return false;
    }
    ++state.visited_nodes;
    return true;
}
} // namespace

static const char* step_shape_type_to_string(TopAbs_ShapeEnum type)
{
    switch (type) {
    case TopAbs_COMPOUND:  return "COMPOUND";
    case TopAbs_COMPSOLID: return "COMPSOLID";
    case TopAbs_SOLID:     return "SOLID";
    case TopAbs_SHELL:     return "SHELL";
    case TopAbs_FACE:      return "FACE";
    case TopAbs_WIRE:      return "WIRE";
    case TopAbs_EDGE:      return "EDGE";
    case TopAbs_VERTEX:    return "VERTEX";
    case TopAbs_SHAPE:     return "SHAPE";
    default:               return "UNKNOWN";
    }
}

static std::string step_label_import_name(const TDF_Label& label,
                                          const TDF_Label& referred_label,
                                          unsigned int& fallback_id)
{
    std::string name;
    Handle(TDataStd_Name) shape_name;
    if (referred_label.FindAttribute(TDataStd_Name::GetID(), shape_name) ||
        label.FindAttribute(TDataStd_Name::GetID(), shape_name)) {
        name = TCollection_AsciiString(shape_name->Get()).ToCString();
    }
    if (name.empty() || !StepPreProcessor::isUtf8(name))
        name = std::to_string(fallback_id++);
    return name;
}

static void collect_step_import_tree_recursive(const Handle(XCAFDoc_ShapeTool)& shape_tool,
                                               const TDF_Label& label,
                                               size_t parent_id,
                                               const std::string& object_name,
                                               const std::string& object_key,
                                               unsigned int& fallback_id,
                                               unsigned int& object_id,
                                               std::vector<StepImportTreeNode>& nodes,
                                               StepTraversalState& traversal,
                                               size_t depth,
                                               const std::atomic<bool>* cancel_requested)
{
    if (!step_traversal_enter(traversal, depth, cancel_requested))
        return;

    TDF_Label referred_label{label};
    const bool is_reference = shape_tool->IsReference(label);
    if (is_reference)
        shape_tool->GetReferredShape(label, referred_label);

    TDF_LabelSequence components;
    const bool has_components = shape_tool->GetComponents(referred_label, components);
    TopoDS_Shape shape;
    const bool has_shape = shape_tool->GetShape(referred_label, shape) && !shape.IsNull();
    const std::string name = step_label_import_name(label, referred_label, fallback_id);

    StepImportTreeNode node;
    node.id = nodes.size() + 1;
    node.parent_id = parent_id;
    node.name = name;
    node.shape_type = has_shape ? step_shape_type_to_string(shape.ShapeType()) : "NO_SHAPE";
    node.is_reference = is_reference;
    node.has_shape = has_shape;
    node.component_count = has_components ? components.Length() : 0;
    if (has_components) {
        node.object_name = name;
        node.object_key = (object_key.empty() ? name : object_key + "/" + name) + "@" + std::to_string(object_id++);
    } else {
        node.object_name = object_name.empty() ? name : object_name;
        node.object_key = object_key.empty() ? node.object_name : object_key;
    }

    nodes.emplace_back(std::move(node));
    if (parent_id > 0 && parent_id <= nodes.size())
        nodes[parent_id - 1].children.push_back(nodes.back().id);
    if (!has_components)
        return;

    const size_t current_id = nodes.back().id;
    const std::string current_key = nodes.back().object_key;
    for (Standard_Integer component_idx = 1; component_idx <= components.Length(); ++component_idx) {
        collect_step_import_tree_recursive(shape_tool, components.Value(component_idx), current_id,
                                           name, current_key, fallback_id, object_id, nodes,
                                           traversal, depth + 1u, cancel_requested);
        if (traversal.limit_reached || traversal.cancelled)
            break;
    }
}

static std::vector<StepImportTreeNode> collect_step_import_tree(const Handle(XCAFDoc_ShapeTool)& shape_tool,
                                                                StepTraversalState& traversal,
                                                                const std::atomic<bool>* cancel_requested)
{
    std::vector<StepImportTreeNode> nodes;
    if (shape_tool.IsNull())
        return nodes;
    TDF_LabelSequence top_level_shapes;
    shape_tool->GetFreeShapes(top_level_shapes);
    unsigned int fallback_id{1};
    unsigned int object_id{1};
    for (Standard_Integer label_idx = 1; label_idx <= top_level_shapes.Length(); ++label_idx) {
        collect_step_import_tree_recursive(shape_tool, top_level_shapes.Value(label_idx), 0, "", "",
                                           fallback_id, object_id, nodes, traversal, 1u, cancel_requested);
        if (traversal.limit_reached || traversal.cancelled)
            break;
    }
    return nodes;
}

bool StepPreProcessor::preprocess(const char* path, std::string &output_path)
{
    boost::nowide::ifstream infile(path);
    if (!infile.good()) {
        throw Slic3r::RuntimeError(std::string("Load step file failed.\nCannot open file for reading.\n"));
        return false;
    }

    boost::filesystem::path temp_path(temporary_dir());
    std::string temp_step_path = temp_path.string() + "/temp.step";
    boost::nowide::remove(temp_step_path.c_str());
    boost::nowide::ofstream temp_file(temp_step_path, std::ios::app);
    std::string temp_line;
    while (std::getline(infile, temp_line)) {
        if (m_encode_type == EncodedType::UTF8) {
            //BBS: continue to judge whether is other type
            if (isUtf8(temp_line)) {
                //BBS: do nothing, but must be checked before checking whether is GBK
            }
            //BBS: not utf8, then maybe GBK
            else if (isGBK(temp_line)) {
                m_encode_type = EncodedType::GBK;
            }
            //BBS: not UTF8 and not GBK, then maybe some kind of special encoded type which we can't handle
            // Load the step as UTF and user will see garbage characters in slicer but we have no solution at the moment
            else {
                m_encode_type = EncodedType::OTHER;
            }
        }
        if (m_encode_type == EncodedType::GBK)
            //BBS: transform to UTF8 format if is GBK
            //todo: use gbkToUtf8 function to replace
            temp_file << decode_path(temp_line.c_str()) << std::endl;
        else
            temp_file << temp_line.c_str() << std::endl;
    }
    temp_file.close();
    infile.close();
    if (m_encode_type == EncodedType::GBK) {
        output_path = temp_step_path;
    } else {
        boost::nowide::remove(temp_step_path.c_str());
        output_path = std::string(path);
    }

    return true;
}

bool StepPreProcessor::isUtf8File(const char* path)
{
    boost::nowide::ifstream infile(path);
    if (!infile.good()) {
        throw Slic3r::RuntimeError(std::string("Load step file failed.\nCannot open file for reading.\n"));
        return false;
    }

    std::string temp_line;
    while (std::getline(infile, temp_line)) {
        if (!isUtf8(temp_line)) {
            infile.close();
            return false;
        }
    }

    infile.close();
    return true;
}

bool StepPreProcessor::isUtf8(const std::string str)
{
    size_t num = 0;
    int i = 0;
    while (i < str.length()) {
        if ((str[i] & 0x80) == 0x00) {
            i++;
        } else if ((num = preNum(str[i])) > 2) {
            i++;
            for (int j = 0; j < num - 1; j++) {
                if ((str[i] & 0xc0) != 0x80)
                    return false;
                i++;
            }
        } else {
            return false;
        }
    }
    return true;
}

bool StepPreProcessor::isGBK(const std::string str) {
    size_t i = 0;
    while (i < str.length()) {
        if (str[i] <= 0x7f) {
            i++;
            continue;
        } else {
            if (str[i] >= 0x81 &&
                str[i] <= 0xfe &&
                str[i + 1] >= 0x40 &&
                str[i + 1] <= 0xfe &&
                str[i + 1] != 0xf7) {
                i += 2;
                continue;
            }
            else {
                return false;
            }
        }
    }
    return true;
}

int StepPreProcessor::preNum(const unsigned char byte) {
    unsigned char mask = 0x80;
    int num = 0;
    for (int i = 0; i < 8; i++) {
        if ((byte & mask) == mask) {
            mask = mask >> 1;
            num++;
        } else {
            break;
        }
    }
    return num;
}

static void getNamedSolids(const TopLoc_Location& location,
                           const std::string& object_name,
                           const std::string& object_key,
                           unsigned int& id,
                           unsigned int& object_id,
                           size_t& tree_node_id,
                           const Handle(XCAFDoc_ShapeTool) shapeTool,
                           const TDF_Label label,
                           std::vector<NamedSolid>& namedSolids,
                           bool isSplitCompound,
                           StepTraversalState& traversal,
                           size_t depth,
                           const std::atomic<bool>* cancel_requested) {
    if (!step_traversal_enter(traversal, depth, cancel_requested))
        return;

    TDF_Label referredLabel{label};
    const size_t current_tree_node_id = tree_node_id++;
    if (shapeTool->IsReference(label))
        shapeTool->GetReferredShape(label, referredLabel);

    std::string name;
    Handle(TDataStd_Name) shapeName;
    if (referredLabel.FindAttribute(TDataStd_Name::GetID(), shapeName) ||
        label.FindAttribute(TDataStd_Name::GetID(), shapeName))
        name = TCollection_AsciiString(shapeName->Get()).ToCString();

    if (name == "" || !StepPreProcessor::isUtf8(name))
        name = std::to_string(id++);
    std::string fullName{name};
    const std::string solid_object_name = object_name.empty() ? fullName : object_name;
    const std::string solid_object_key = object_key.empty() ? solid_object_name : object_key;

    TopLoc_Location localLocation = location * shapeTool->GetLocation(label);
    TDF_LabelSequence components;
    if (shapeTool->GetComponents(referredLabel, components)) {
        const std::string current_object_key = (object_key.empty() ? fullName : object_key + "/" + fullName) + "@" + std::to_string(object_id++);
        for (Standard_Integer compIndex = 1; compIndex <= components.Length(); ++compIndex) {
            getNamedSolids(localLocation, fullName, current_object_key, id, object_id, tree_node_id,
                           shapeTool, components.Value(compIndex), namedSolids, isSplitCompound,
                           traversal, depth + 1u, cancel_requested);
            if (traversal.limit_reached || traversal.cancelled)
                break;
        }
    } else {
        if (namedSolids.size() >= MaxStepNamedSolids) {
            traversal.limit_reached = true;
            return;
        }
        TopoDS_Shape shape;
        TopExp_Explorer explorer;
        shapeTool->GetShape(referredLabel, shape);
        TopAbs_ShapeEnum shape_type = shape.ShapeType();
        BRepBuilderAPI_Transform transform(shape, localLocation, Standard_True);
        int                      i = 0;
        switch (shape_type) {
        case TopAbs_COMPOUND:
            if (!isSplitCompound) {
                namedSolids.emplace_back(TopoDS::Compound(transform.Shape()), fullName,
                                         solid_object_name, solid_object_key, current_tree_node_id);
                break;
            }
        case TopAbs_COMPSOLID:
            if (!isSplitCompound) {
                namedSolids.emplace_back(TopoDS::CompSolid(transform.Shape()), fullName,
                                         solid_object_name, solid_object_key, current_tree_node_id);
            } else {
                for (explorer.Init(transform.Shape(), TopAbs_SOLID); explorer.More(); explorer.Next()) {
                    if (cancel_requested != nullptr && cancel_requested->load()) {
                        traversal.cancelled = true;
                        break;
                    }
                    if (namedSolids.size() >= MaxStepNamedSolids) {
                        traversal.limit_reached = true;
                        break;
                    }
                    i++;
                    const TopoDS_Shape& currentShape = explorer.Current();
                    namedSolids.emplace_back(TopoDS::Solid(currentShape), fullName + "-SOLID-" + std::to_string(i),
                                             solid_object_name, solid_object_key, current_tree_node_id);
                }
            }
            break;
        case TopAbs_SOLID:
            namedSolids.emplace_back(TopoDS::Solid(transform.Shape()), fullName,
                                     solid_object_name, solid_object_key, current_tree_node_id);
            break;
        case TopAbs_SHELL:
            namedSolids.emplace_back(TopoDS::Shell(transform.Shape()), fullName,
                                     solid_object_name, solid_object_key, current_tree_node_id);
            break;
        default:
            break;
        }
    }
}

//bool load_step(const char *path, Model *model, bool& is_cancel,
//               double linear_defletion/*=0.003*/,
//               double angle_defletion/*= 0.5*/,
//               bool isSplitCompound,
//               ImportStepProgressFn stepFn, StepIsUtf8Fn isUtf8Fn, long& mesh_face_num)
//{
//    bool cb_cancel = false;
//    if (stepFn) {
//        stepFn(LOAD_STEP_STAGE_READ_FILE, 0, 1, cb_cancel);
//        is_cancel = cb_cancel;
//        if (cb_cancel) {
//            return false;
//        }
//    }
//
//    if (!StepPreProcessor::isUtf8File(path) && isUtf8Fn)
//        isUtf8Fn(false);
//    std::string file_after_preprocess = std::string(path);
//
//    std::vector<NamedSolid> namedSolids;
//    Handle(TDocStd_Document) document;
//    Handle(XCAFApp_Application) application = XCAFApp_Application::GetApplication();
//    application->NewDocument(file_after_preprocess.c_str(), document);
//    STEPCAFControl_Reader reader;
//    reader.SetNameMode(true);
//    //BBS: Todo, read file is slow which cause the progress_bar no update and gui no response
//    IFSelect_ReturnStatus stat = reader.ReadFile(file_after_preprocess.c_str());
//    if (stat != IFSelect_RetDone || !reader.Transfer(document)) {
//        application->Close(document);
//        throw std::logic_error{ std::string{"Could not read '"} + path + "'" };
//        return false;
//    }
//    Handle(XCAFDoc_ShapeTool) shapeTool = XCAFDoc_DocumentTool::ShapeTool(document->Main());
//    TDF_LabelSequence topLevelShapes;
//    shapeTool->GetFreeShapes(topLevelShapes);
//
//    unsigned int id{1};
//    Standard_Integer topShapeLength = topLevelShapes.Length() + 1;
//    auto stage_unit2 = topShapeLength / LOAD_STEP_STAGE_UNIT_NUM + 1;
//
//    for (Standard_Integer iLabel = 1; iLabel < topShapeLength; ++iLabel) {
//        if (stepFn) {
//            if ((iLabel % stage_unit2) == 0) {
//                stepFn(LOAD_STEP_STAGE_GET_SOLID, iLabel, topShapeLength, cb_cancel);
//                is_cancel = cb_cancel;
//            }
//            if (cb_cancel) {
//                shapeTool.reset(nullptr);
//                application->Close(document);
//                return false;
//            }
//        }
//        getNamedSolids(TopLoc_Location{}, "", id, shapeTool, topLevelShapes.Value(iLabel), namedSolids, isSplitCompound);
//    }
//
//    std::vector<stl_file> stl;
//    stl.resize(namedSolids.size());
//    tbb::parallel_for(tbb::blocked_range<size_t>(0, namedSolids.size()), [&](const tbb::blocked_range<size_t> &range) {
//        for (size_t i = range.begin(); i < range.end(); i++) {
//            BRepMesh_IncrementalMesh mesh(namedSolids[i].solid, linear_defletion, false, angle_defletion, true);
//            // BBS: calculate total number of the nodes and triangles
//            int aNbNodes     = 0;
//            int aNbTriangles = 0;
//            for (TopExp_Explorer anExpSF(namedSolids[i].solid, TopAbs_FACE); anExpSF.More(); anExpSF.Next()) {
//                TopLoc_Location aLoc;
//                Handle(Poly_Triangulation) aTriangulation = BRep_Tool::Triangulation(TopoDS::Face(anExpSF.Current()), aLoc);
//                if (!aTriangulation.IsNull()) {
//                    aNbNodes += aTriangulation->NbNodes();
//                    aNbTriangles += aTriangulation->NbTriangles();
//                }
//            }
//
//            if (aNbTriangles == 0 || aNbNodes == 0)
//                // BBS: No triangulation on the shape.
//                continue;
//
//            stl[i].stats.type                = inmemory;
//            stl[i].stats.number_of_facets    = (uint32_t) aNbTriangles;
//            stl[i].stats.original_num_facets = stl[i].stats.number_of_facets;
//            stl_allocate(&stl[i]);
//
//            std::vector<Vec3f> points;
//            points.reserve(aNbNodes);
//            // BBS: count faces missing triangulation
//            Standard_Integer aNbFacesNoTri = 0;
//            // BBS: fill temporary triangulation
//            Standard_Integer aNodeOffset    = 0;
//            Standard_Integer aTriangleOffet = 0;
//            for (TopExp_Explorer anExpSF(namedSolids[i].solid, TopAbs_FACE); anExpSF.More(); anExpSF.Next()) {
//                const TopoDS_Shape &aFace = anExpSF.Current();
//                TopLoc_Location     aLoc;
//                Handle(Poly_Triangulation) aTriangulation = BRep_Tool::Triangulation(TopoDS::Face(aFace), aLoc);
//                if (aTriangulation.IsNull()) {
//                    ++aNbFacesNoTri;
//                    continue;
//                }
//                // BBS: copy nodes
//                gp_Trsf aTrsf = aLoc.Transformation();
//                for (Standard_Integer aNodeIter = 1; aNodeIter <= aTriangulation->NbNodes(); ++aNodeIter) {
//                    gp_Pnt aPnt = aTriangulation->Node(aNodeIter);
//                    aPnt.Transform(aTrsf);
//                    points.emplace_back(std::move(Vec3f(aPnt.X(), aPnt.Y(), aPnt.Z())));
//                }
//                // BBS: copy triangles
//                const TopAbs_Orientation anOrientation = anExpSF.Current().Orientation();
//                Standard_Integer anId[3] = {};
//                for (Standard_Integer aTriIter = 1; aTriIter <= aTriangulation->NbTriangles(); ++aTriIter) {
//                    Poly_Triangle aTri = aTriangulation->Triangle(aTriIter);
//
//                    aTri.Get(anId[0], anId[1], anId[2]);
//                    if (anOrientation == TopAbs_REVERSED)
//                        std::swap(anId[1], anId[2]);
//                    // BBS: save triangles facets
//                    stl_facet facet;
//                    facet.vertex[0] = points[anId[0] + aNodeOffset - 1].cast<float>();
//                    facet.vertex[1] = points[anId[1] + aNodeOffset - 1].cast<float>();
//                    facet.vertex[2] = points[anId[2] + aNodeOffset - 1].cast<float>();
//                    facet.extra[0]  = 0;
//                    facet.extra[1]  = 0;
//                    stl_normal normal;
//                    stl_calculate_normal(normal, &facet);
//                    stl_normalize_vector(normal);
//                    facet.normal                                      = normal;
//                    stl[i].facet_start[aTriangleOffet + aTriIter - 1] = facet;
//                }
//
//                aNodeOffset += aTriangulation->NbNodes();
//                aTriangleOffet += aTriangulation->NbTriangles();
//            }
//        }
//    });
//
//    if (mesh_face_num != -1) {
//        for (size_t i = 0; i < stl.size(); i++) {
//            // Test for overflow
//            mesh_face_num += stl[i].stats.number_of_facets;
//        }
//        return true;
//    }
//
//    ModelObject *new_object = model->add_object();
//    const char * last_slash = strrchr(path, DIR_SEPARATOR);
//    new_object->name.assign((last_slash == nullptr) ? path : last_slash + 1);
//    new_object->input_file = path;
//
//    auto stage_unit3 = stl.size() / LOAD_STEP_STAGE_UNIT_NUM + 1;
//    for (size_t i = 0; i < stl.size(); i++) {
//        if (stepFn) {
//            if ((i % stage_unit3) == 0) {
//                stepFn(LOAD_STEP_STAGE_GET_MESH, i, stl.size(), cb_cancel);
//                is_cancel = cb_cancel;
//            }
//            if (cb_cancel) {
//                model->delete_object(new_object);
//                shapeTool.reset(nullptr);
//                application->Close(document);
//                return false;
//            }
//        }
//
//        //BBS: maybe mesh is empty from step file. Don't add
//        if (stl[i].stats.number_of_facets > 0) {
//            TriangleMesh triangle_mesh;
//            triangle_mesh.from_stl(stl[i]);
//            ModelVolume* new_volume = new_object->add_volume(std::move(triangle_mesh));
//            new_volume->name = namedSolids[i].name;
//            new_volume->source.input_file = path;
//            new_volume->source.object_idx = (int)model->objects.size() - 1;
//            new_volume->source.volume_idx = (int)new_object->volumes.size() - 1;
//        }
//    }
//
//    shapeTool.reset(nullptr);
//    application->Close(document);
//
//    //BBS: no valid shape from the step, delete the new object as well
//    if (new_object->volumes.size() == 0) {
//        model->delete_object(new_object);
//        return false;
//    }
//
//    return true;
//}

Step::Step(fs::path path, ImportStepProgressFn stepFn, StepIsUtf8Fn isUtf8Fn):
    m_stepFn(stepFn),
    m_utf8Fn(isUtf8Fn)
{
    m_path = path.string();
    m_app->NewDocument(TCollection_ExtendedString("BinXCAF"), m_doc);
}

Step::Step(std::string path, ImportStepProgressFn stepFn, StepIsUtf8Fn isUtf8Fn) :
    m_path(path),
    m_stepFn(stepFn),
    m_utf8Fn(isUtf8Fn)
{
    m_app->NewDocument(TCollection_ExtendedString("BinXCAF"), m_doc);
}

Step::~Step()
{
    m_app->Close(m_doc);
}

void Step::update_process(int load_stage, int current, int total, bool& cancel)
{
    if (m_stepFn) {
        m_stepFn(load_stage, current, total, cancel);
    }
}

Step::Step_Status Step::load()
{
    if (!StepPreProcessor::isUtf8File(m_path.c_str()) && m_utf8Fn) {
        m_utf8Fn(false);
        return Step_Status::LOAD_ERROR;
    }
    std::atomic<bool> stop_load_flag = false;
    std::atomic<bool> cancel_requested{false};
    Handle(StepProgressIncdicator) incdicator = new StepProgressIncdicator(stop_load_flag);
    bool task_result = false;
    bool cb_cancel = false;
    int progress = 0;
    bool load_result = false;
    auto task = new boost::thread(Slic3r::create_thread([&]() -> void {

        STEPCAFControl_Reader reader;
        reader.SetNameMode(true);
        IFSelect_ReturnStatus stat = reader.ReadFile(m_path.c_str());
        if (cancel_requested.load()) return;
        progress = 3;
        if (stat != IFSelect_RetDone || !reader.Transfer(m_doc, incdicator->Start())) {
            load_result = false;
            task_result = true;
            return;
        }
        if (cancel_requested.load()) return;
        progress = 6;
        m_shape_tool = XCAFDoc_DocumentTool::ShapeTool(m_doc->Main());
        TDF_LabelSequence topLevelShapes;
        m_shape_tool->GetFreeShapes(topLevelShapes);
        unsigned int id{1};
        unsigned int object_id{1};
        size_t tree_node_id{1};
        StepTraversalState traversal;
        m_name_solids.clear();
        Standard_Integer topShapeLength = topLevelShapes.Length() + 1;
        for (Standard_Integer iLabel = 1; iLabel < topShapeLength; ++iLabel) {
            if (cancel_requested.load()) return;
            getNamedSolids(TopLoc_Location{}, "", "", id, object_id, tree_node_id,
                           m_shape_tool, topLevelShapes.Value(iLabel), m_name_solids, false,
                           traversal, 1u, &cancel_requested);
            if (traversal.limit_reached || traversal.cancelled)
                break;
        }
        if (traversal.limit_reached) {
            BOOST_LOG_TRIVIAL(error) << "STEP import rejected: XCAF traversal exceeds "
                                     << MaxStepAssemblyNodes << " nodes or "
                                     << MaxStepAssemblyDepth << " levels";
            load_result = false;
            task_result = true;
            return;
        }
        if (traversal.cancelled)
            return;
        progress = 10;
        load_result = true;
        task_result = true;
    }));
    while (!task_result) {
        boost::this_thread::sleep_for(boost::chrono::milliseconds(200));
        update_process(LOAD_STEP_STAGE_READ_FILE, progress, 10, cb_cancel);
        if (cb_cancel) {
            cancel_requested.store(true);
            stop_load_flag.store(true);
            if (task) {
                if (task->joinable()) {
                    task->join();
                    delete task;
                }
            }
            return Step_Status::CANCEL;
        }
    }
    if (task){
        if (task->joinable()) {
            task->join();
            delete task;
        }
    }
    if (load_result) {
        return Step_Status::LOAD_SUCCESS;
    }else {
        return Step_Status::LOAD_ERROR;
    }
    
}

Step::Step_Status Step::mesh(Model* model,
                             bool& is_cancel,
                             bool isSplitCompound,
                             double linear_defletion/*=0.003*/,
                             double angle_defletion/*= 0.5*/)

{
    is_cancel = false;
    bool task_result = false;
    bool cb_cancel = false;
    std::atomic<bool> cancel_requested{false};
    std::atomic<bool> traversal_failed{false};
    float progress = .0;
    std::atomic<int> meshed_solid_num = 0;
    std::vector<NamedSolid> namedSolids;
    float progress_2 = .0;
    const char* last_slash = strrchr(m_path.c_str(), DIR_SEPARATOR);
    const std::string fallback_object_name = (last_slash == nullptr) ? m_path.c_str() : last_slash + 1;
    std::vector<ModelObject*> created_objects;
    std::vector<StepImportTreeNode> step_import_tree_nodes;

    auto task = new boost::thread(Slic3r::create_thread([&]() -> void {
        TDF_LabelSequence topLevelShapes;
        m_shape_tool->GetFreeShapes(topLevelShapes);
        StepTraversalState tree_traversal;
        step_import_tree_nodes = collect_step_import_tree(m_shape_tool, tree_traversal, &cancel_requested);
        if (tree_traversal.limit_reached) {
            BOOST_LOG_TRIVIAL(error) << "STEP import rejected: assembly tree exceeds "
                                     << MaxStepAssemblyNodes << " nodes or "
                                     << MaxStepAssemblyDepth << " levels";
            traversal_failed.store(true);
            task_result = true;
            return;
        }
        if (tree_traversal.cancelled)
            return;
        unsigned int id{ 1 };
        unsigned int object_id{1};
        size_t tree_node_id{1};
        StepTraversalState solid_traversal;
        Standard_Integer topShapeLength = topLevelShapes.Length() + 1;
        
        for (Standard_Integer iLabel = 1; iLabel < topShapeLength; ++iLabel) {
            progress = static_cast<double>(iLabel) / (topShapeLength-1);
            if (cancel_requested.load())
                return;
            getNamedSolids(TopLoc_Location{}, "", "", id, object_id, tree_node_id,
                           m_shape_tool, topLevelShapes.Value(iLabel), namedSolids, isSplitCompound,
                           solid_traversal, 1u, &cancel_requested);
            if (solid_traversal.limit_reached || solid_traversal.cancelled)
                break;
        }
        if (solid_traversal.limit_reached) {
            BOOST_LOG_TRIVIAL(error) << "STEP import rejected: solid traversal exceeds "
                                     << MaxStepAssemblyNodes << " nodes, "
                                     << MaxStepAssemblyDepth << " levels, or "
                                     << MaxStepNamedSolids << " solids";
            traversal_failed.store(true);
            task_result = true;
            return;
        }
        if (solid_traversal.cancelled)
            return;

        std::vector<stl_file> stl;
        stl.resize(namedSolids.size());
        tbb::parallel_for(tbb::blocked_range<size_t>(0, namedSolids.size()), [&](const tbb::blocked_range<size_t>& range) {
            for (size_t i = range.begin(); i < range.end(); i++) {
                if (cancel_requested.load())
                    return;
                BRepMesh_IncrementalMesh mesh(namedSolids[i].solid, linear_defletion, false, angle_defletion, true);
                // BBS: calculate total number of the nodes and triangles
                int aNbNodes = 0;
                int aNbTriangles = 0;
                for (TopExp_Explorer anExpSF(namedSolids[i].solid, TopAbs_FACE); anExpSF.More(); anExpSF.Next()) {
                    TopLoc_Location aLoc;
                    Handle(Poly_Triangulation) aTriangulation = BRep_Tool::Triangulation(TopoDS::Face(anExpSF.Current()), aLoc);
                    if (!aTriangulation.IsNull()) {
                        aNbNodes += aTriangulation->NbNodes();
                        aNbTriangles += aTriangulation->NbTriangles();
                    }
                }

                if (aNbTriangles == 0 || aNbNodes == 0)
                    // BBS: No triangulation on the shape.
                    continue;

                stl[i].stats.type = inmemory;
                stl[i].stats.number_of_facets = (uint32_t)aNbTriangles;
                stl[i].stats.original_num_facets = stl[i].stats.number_of_facets;
                stl_allocate(&stl[i]);

                std::vector<Vec3f> points;
                points.reserve(aNbNodes);
                // BBS: count faces missing triangulation
                Standard_Integer aNbFacesNoTri = 0;
                // BBS: fill temporary triangulation
                Standard_Integer aNodeOffset = 0;
                Standard_Integer aTriangleOffet = 0;
                for (TopExp_Explorer anExpSF(namedSolids[i].solid, TopAbs_FACE); anExpSF.More(); anExpSF.Next()) {
                    const TopoDS_Shape& aFace = anExpSF.Current();
                    TopLoc_Location     aLoc;
                    Handle(Poly_Triangulation) aTriangulation = BRep_Tool::Triangulation(TopoDS::Face(aFace), aLoc);
                    if (aTriangulation.IsNull()) {
                        ++aNbFacesNoTri;
                        continue;
                    }
                    // BBS: copy nodes
                    gp_Trsf aTrsf = aLoc.Transformation();
                    for (Standard_Integer aNodeIter = 1; aNodeIter <= aTriangulation->NbNodes(); ++aNodeIter) {
                        gp_Pnt aPnt = aTriangulation->Node(aNodeIter);
                        aPnt.Transform(aTrsf);
                        points.emplace_back(std::move(Vec3f(aPnt.X(), aPnt.Y(), aPnt.Z())));
                    }
                    // BBS: copy triangles
                    const TopAbs_Orientation anOrientation = anExpSF.Current().Orientation();
                    Standard_Integer anId[3] = {};
                    for (Standard_Integer aTriIter = 1; aTriIter <= aTriangulation->NbTriangles(); ++aTriIter) {
                        Poly_Triangle aTri = aTriangulation->Triangle(aTriIter);

                        aTri.Get(anId[0], anId[1], anId[2]);
                        if (anOrientation == TopAbs_REVERSED)
                            std::swap(anId[1], anId[2]);
                        // BBS: save triangles facets
                        stl_facet facet;
                        facet.vertex[0] = points[anId[0] + aNodeOffset - 1].cast<float>();
                        facet.vertex[1] = points[anId[1] + aNodeOffset - 1].cast<float>();
                        facet.vertex[2] = points[anId[2] + aNodeOffset - 1].cast<float>();
                        facet.extra[0] = 0;
                        facet.extra[1] = 0;
                        stl_normal normal;
                        stl_calculate_normal(normal, &facet);
                        stl_normalize_vector(normal);
                        facet.normal = normal;
                        stl[i].facet_start[aTriangleOffet + aTriIter - 1] = facet;
                    }

                    aNodeOffset += aTriangulation->NbNodes();
                    aTriangleOffet += aTriangulation->NbTriangles();
                }
                meshed_solid_num.fetch_add(1, std::memory_order_relaxed);
            }
        });
        if (cancel_requested.load())
            return;

        std::map<std::string, std::vector<size_t>> object_to_solid_indices;
        std::map<std::string, std::string> object_key_to_name;
        std::map<std::string, int> object_key_to_model_idx;
        std::vector<std::string> object_order;
        for (size_t i = 0; i < stl.size(); i++) {
            progress_2 = static_cast<float>(i) / stl.size();
            if (cancel_requested.load())
                return;

            if (stl[i].stats.number_of_facets > 0) {
                const std::string object_name_value = namedSolids[i].object_name.empty() ? fallback_object_name : namedSolids[i].object_name;
                const std::string key = namedSolids[i].object_key.empty() ? object_name_value : namedSolids[i].object_key;
                if (object_to_solid_indices.find(key) == object_to_solid_indices.end()) {
                    object_order.push_back(key);
                    object_key_to_name[key] = object_name_value;
                }
                object_to_solid_indices[key].push_back(i);
            }
        }

        for (const std::string& key : object_order) {
            if (cancel_requested.load())
                return;
            ModelObject *new_object = model->add_object();
            created_objects.push_back(new_object);
            new_object->name = object_key_to_name[key];
            new_object->input_file = m_path.c_str();
            const int object_idx = int(model->objects.size()) - 1;
            object_key_to_model_idx[key] = object_idx;

            for (size_t solid_idx : object_to_solid_indices[key]) {
                TriangleMesh triangle_mesh;
                triangle_mesh.from_stl(stl[solid_idx]);
                ModelVolume* new_volume = new_object->add_volume(std::move(triangle_mesh));
                new_volume->name = namedSolids[solid_idx].name;
                new_volume->source.input_file = m_path.c_str();
                new_volume->source.object_idx = object_idx;
                new_volume->source.volume_idx = (int)new_object->volumes.size() - 1;
                const std::string guid = new_volume->ensure_part_guid();
                const size_t node_id = namedSolids[solid_idx].tree_node_id;
                if (node_id > 0 && node_id <= step_import_tree_nodes.size()) {
                    StepImportTreeNode& node = step_import_tree_nodes[node_id - 1];
                    node.model_object_idx = object_idx;
                    node.model_volume_indices.push_back(new_volume->source.volume_idx);
                    node.part_guids.push_back(guid);
                }
            }
        }

        for (StepImportTreeNode& node : step_import_tree_nodes) {
            auto object_idx = object_key_to_model_idx.find(node.object_key);
            if (object_idx != object_key_to_model_idx.end())
                node.model_object_idx = object_idx->second;
        }
        if (!created_objects.empty()) {
            model->step_import_path = m_path;
            model->step_import_tree_nodes = std::move(step_import_tree_nodes);
            BOOST_LOG_TRIVIAL(info) << "STEP import tree: nodes=" << model->step_import_tree_nodes.size()
                                    << ", objects=" << created_objects.size();
        }
        task_result = true;
    }));

    while (!task_result) {
        boost::this_thread::sleep_for(boost::chrono::milliseconds(300));
        if (progress_2 > 0) {
            // third progress
            update_process(LOAD_STEP_STAGE_GET_MESH, static_cast<int>(progress_2 * 100), 100, cb_cancel);
        }else {
            if (meshed_solid_num.load()) {
                // second progress
                int meshed_solid = meshed_solid_num.load();
                update_process(LOAD_STEP_STAGE_GET_SOLID, static_cast<int>((float)meshed_solid / namedSolids.size() * 10) + 10, 20, cb_cancel);
            } else {
                if (progress > 0) {
                    // first progress
                    update_process(LOAD_STEP_STAGE_GET_SOLID, static_cast<int>(progress * 10), 20, cb_cancel);
                }
            }
        }
        
        
        if (cb_cancel) {
            cancel_requested.store(true);
            if (task) {
                if (task->joinable()) {
                    task->join();
                    delete task;
                }
            }
            for (ModelObject *object : created_objects)
                model->delete_object(object);
            is_cancel = true;
            return Step_Status::CANCEL;
        }
    }
    if (task) {
        if (task->joinable()) {
            task->join();
            delete task;
        }
    }

    if (traversal_failed.load())
        return Step_Status::MESH_ERROR;

    //BBS: no valid shape from the step, delete the new object as well
    if (created_objects.empty())
        return Step_Status::MESH_ERROR;
    return Step_Status::MESH_SUCCESS;
}

void Step::clean_mesh_data()
{
    for (const auto& name_solid : m_name_solids) {
        BRepTools::Clean(name_solid.solid);
    }
}

unsigned int Step::get_triangle_num(double linear_defletion, double angle_defletion)
{
    unsigned int tri_num = 0;
    try {
        Handle(StepProgressIncdicator) progress = new StepProgressIncdicator(m_stop_mesh);
        clean_mesh_data();
        IMeshTools_Parameters param;
        param.Deflection = linear_defletion;
        param.Angle = angle_defletion;
        param.InParallel = true;
        for (int i = 0; i < m_name_solids.size(); ++i) {
            BRepMesh_IncrementalMesh mesh(m_name_solids[i].solid, param, progress->Start());
            for (TopExp_Explorer anExpSF(m_name_solids[i].solid, TopAbs_FACE); anExpSF.More(); anExpSF.Next()) {
                TopLoc_Location aLoc;
                Handle(Poly_Triangulation) aTriangulation = BRep_Tool::Triangulation(TopoDS::Face(anExpSF.Current()), aLoc);
                if (!aTriangulation.IsNull()) {
                    tri_num += aTriangulation->NbTriangles();
                }
            }
            if (m_stop_mesh.load()) {
                return 0;
            }
        }
    } catch(Exception e) {
        return 0;
    }
    
    return tri_num;
}

unsigned int Step::get_triangle_num_tbb(double linear_defletion, double angle_defletion)
{
    unsigned int tri_num = 0;
    clean_mesh_data();
    tbb::parallel_for(tbb::blocked_range<size_t>(0, m_name_solids.size()),
    [&](const tbb::blocked_range<size_t>& range) {
        for (size_t i = range.begin(); i < range.end(); i++) {
            unsigned int solids_tri_num = 0;
            BRepMesh_IncrementalMesh mesh(m_name_solids[i].solid, linear_defletion, false, angle_defletion, true);
            for (TopExp_Explorer anExpSF(m_name_solids[i].solid, TopAbs_FACE); anExpSF.More(); anExpSF.Next()) {
                TopLoc_Location aLoc;
                Handle(Poly_Triangulation) aTriangulation = BRep_Tool::Triangulation(TopoDS::Face(anExpSF.Current()), aLoc);
                if (!aTriangulation.IsNull()) {
                    solids_tri_num += aTriangulation->NbTriangles();
                }
            }
            m_name_solids[i].tri_face_cout = solids_tri_num;
        }

    });
    for (int i = 0; i < m_name_solids.size(); ++i) {
        tri_num += m_name_solids[i].tri_face_cout;
    }
    return tri_num;
}

}; // namespace Slic3r
