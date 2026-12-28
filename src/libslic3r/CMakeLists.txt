cmake_minimum_required(VERSION 3.13)
project(libslic3r)

include(PrecompiledHeader)
include(SurfacePaint/sources.cmake)
configure_file(DataDirectoryVersion.hpp.in ${CMAKE_CURRENT_BINARY_DIR}/DataDirectoryVersion.hpp @ONLY)

string(TIMESTAMP COMPILE_TIME %Y%m%d-%H%M%S)
set(SLIC3R_BUILD_TIME ${COMPILE_TIME})

set(AUTOMATION_TOOL OFF)
#if(${PROJECT_VERSION_EXTRA} STREQUAL "Alpha")
#    set(AUTOMATION_TOOL ON)
#endif()

set(AUTO_CONVERT_3MF OFF)
set(GUI_SIMPLE ON)

message("aaaa SLIC3R_APP_NAME=${SLIC3R_APP_NAME}")
if(EXISTS "${CMAKE_CURRENT_BINARY_DIR}/libslic3r_version.h")
    if(GENERATE_ORCA_HEADER OR CREALITY_ISOLATE_METADATA)
        message("libslic3r_version is exists")
        file(READ "${CMAKE_CURRENT_SOURCE_DIR}/libslic3r_version.h.in" SLIC3R_VERSION_FILE OFFSET 2 LIMIT 1)
        if("${SLIC3R_VERSION_FILE}" MATCHES  "1")
            message(STATUS "need to update libslic3r_version.h")
            configure_file(${CMAKE_CURRENT_SOURCE_DIR}/libslic3r_version.h.in ${CMAKE_CURRENT_BINARY_DIR}/libslic3r_version.h @ONLY)
        endif()
    endif()
else()
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/libslic3r_version.h.in ${CMAKE_CURRENT_BINARY_DIR}/libslic3r_version.h @ONLY)
endif()
message("xxxx SLIC3R_APP_NAME=${SLIC3R_APP_NAME}")

if (MINGW)
    add_compile_options(-Wa,-mbig-obj)
endif ()

set(OpenVDBUtils_SOURCES "")


if (TARGET openvdb_libs)
    set(OpenVDBUtils_SOURCES OpenVDBUtils.cpp OpenVDBUtils.hpp)
endif()

set(lisbslic3r_sources
    DoubleWallCoverage.cpp
    DoubleWallCoverage.hpp
    DataDirectoryMigration.cpp
    DataDirectoryMigration.hpp
    PresetMigrationValidation.cpp
    ArcFitter.cpp
    ArcFitter.hpp
    pchheader.cpp
    pchheader.hpp
    AdaptiveLayerMerge.cpp
    AdaptiveLayerMerge.hpp
    MultiDiameterDiagnostics.hpp
    MultiDiameterDiagnostics.cpp
    MultiDiameterModel.hpp
    MultiDiameterModel.cpp
    MultiDiameterContactGeometry.cpp
    MultiDiameterContactGrid.hpp
    MultiDiameterPathClearance.hpp
    SupportMergePlan.hpp
    SupportMergePlan.cpp
    AdhesionPlan.hpp
    AdhesionPlan.cpp
    MultiDiameterModelInput.cpp
    MultiDiameterSegmentation.cpp
    MultiDiameterWalls.cpp
    MultiDiameterRecovery.cpp
    MultiDiameterValidation.cpp
    MultiDiameterSurfaces.cpp
    MultiDiameterFillSurfaceCache.hpp
    MultiDiameterFillPlan.cpp
    MultiDiameterInfill.cpp
    AABBTreeIndirect.hpp
    AABBTreeLines.hpp
    AABBMesh.hpp
    AABBMesh.cpp
    ZAA.cpp
    ZAA.hpp
    Algorithm/PathSorting.hpp
    Algorithm/RegionExpansion.hpp
    Algorithm/RegionExpansion.cpp
    Algorithm/LineSplit.cpp
    Algorithm/LineSplit.hpp
    AnyPtr.hpp
    BoundingBox.cpp
    BoundingBox.hpp
    BridgeDetector.cpp
    BridgeDetector.hpp
    FaceDetector.cpp
    FaceDetector.hpp
    Brim.cpp
    Brim.hpp
    BrimEarsPoint.hpp
    BuildVolume.cpp
    BuildVolume.hpp
    Circle.cpp
    Circle.hpp
    clipper.cpp
    clipper.hpp
    ClipperUtils.cpp
    ClipperUtils.hpp
    Clipper2Utils.cpp
    Clipper2Utils.hpp
    Clipper2ZUtils.hpp
    ClipperZUtils.hpp
    Color.cpp
    Color.hpp
    ColorSpaceConversion.hpp
    ColorSolver.cpp
    ColorSolver.hpp
    Config.cpp
    Config.hpp
    FilamentCompatibility.cpp
    FilamentCompatibility.hpp
    CurveAnalyzer.cpp
    CurveAnalyzer.hpp
    EdgeGrid.cpp
    EdgeGrid.hpp
    ElephantFootCompensation.cpp
    ElephantFootCompensation.hpp
    Emboss.cpp
    Emboss.hpp
    EmbossShape.hpp
    enum_bitmask.hpp
    ExPolygon.cpp
    ExPolygon.hpp
    ExPolygonSerialize.hpp
    ExPolygonsIndex.cpp
    ExPolygonsIndex.hpp
    Extruder.cpp
    Extruder.hpp
    ExtrusionEntity.cpp
    ExtrusionEntity.hpp
    ExtrusionEntityCollection.cpp
    ExtrusionEntityCollection.hpp
    ExtrusionSimulator.cpp
    ExtrusionSimulator.hpp
    SkeletonFlushDensitySimulator.cpp
    SkeletonFlushDensitySimulator.hpp
    FileParserError.hpp
    Fill/Fill.cpp
    Fill/Fill.hpp
    Fill/Fill3DHoneycomb.cpp
    Fill/Fill3DHoneycomb.hpp
    Fill/FillAdaptive.cpp
    Fill/FillAdaptive.hpp
    Fill/FillBase.cpp
    Fill/FillBase.hpp
    Fill/FillConcentric.cpp
    Fill/FillConcentric.hpp
    Fill/FillConcentricInternal.cpp
    Fill/FillConcentricInternal.hpp
    Fill/FillFloatingConcentric.cpp
    Fill/FillFloatingConcentric.hpp
    Fill/NarrowInfill.hpp
    Fill/FillCrossHatch.cpp
    Fill/FillCrossHatch.hpp
    Fill/FillHoneycomb.cpp
    Fill/FillHoneycomb.hpp
	Fill/FillCross.cpp
    Fill/FillCross.hpp
    Fill/FillGyroid.cpp
    Fill/FillGyroid.hpp
    Fill/FillPlanePath.cpp
    Fill/FillPlanePath.hpp
    Fill/FillLine.cpp
    Fill/FillLine.hpp
    Fill/FillLightning.cpp
    Fill/FillLightning.hpp
    Fill/Lightning/DistanceField.cpp
    Fill/Lightning/DistanceField.hpp
    Fill/Lightning/Generator.cpp
    Fill/Lightning/Generator.hpp
    Fill/Lightning/Layer.cpp
    Fill/Lightning/Layer.hpp
    Fill/Lightning/TreeNode.cpp
    Fill/Lightning/TreeNode.hpp
	Fill/Cross/SierpinskiFillProvider.h
    Fill/Cross/SierpinskiFillProvider.cpp
    Fill/Cross/SierpinskiFill.h
    Fill/Cross/SierpinskiFill.cpp
    Fill/Cross/ImageBasedDensityProvider.h
    Fill/Cross/ImageBasedDensityProvider.cpp
    Fill/FillRectilinear.cpp
    Fill/FillRectilinear.hpp
	Fill/FillQuarter.cpp
    Fill/FillQuarter.hpp
	Fill/FillTetrahedral.cpp
    Fill/FillTetrahedral.hpp
	Fill/Quarter/NoZigZagConnectorProcessor.cpp
    Fill/Quarter/NoZigZagConnectorProcessor.h
	Fill/Quarter/ZigzagConnectorProcessor.cpp
    Fill/Quarter/ZigzagConnectorProcessor.h
    Fill/FillTpmsD.cpp
    Fill/FillTpmsD.hpp
	Fill/FillTpmsGradual.cpp
    Fill/FillTpmsGradual.hpp
    Fill/FillField.cpp
    Fill/FillField.hpp
	Fill/FillTpmsFK.cpp
	Fill/FillTpmsFK.hpp
    Flow.cpp
    Flow.hpp
    FlushVolCalc.cpp
    FlushVolCalc.hpp
    format.hpp
    Format/3mf.cpp
    Format/3mf.hpp
    Format/bbs_3mf.cpp
    Format/bbs_3mf.hpp
    Format/ThreeMFArchive.hpp
    Format/DualWall3mf.cpp
    Format/DualWall3mf.hpp
    Format/DualWallFilamentFallback.cpp
    Format/DualWallFilamentFallback.hpp
    Format/AMF.cpp
    Format/AMF.hpp
    Format/OBJ.cpp
    Format/OBJ.hpp
    Format/objparser.cpp
    Format/objparser.hpp
    Format/STEP.cpp
    Format/STEP.hpp
    Format/step_func_def.hpp
    Format/STL.cpp
    Format/STL.hpp
    Format/SL1.hpp
    Format/SL1.cpp
	Format/svg.hpp
    Format/svg.cpp
    Format/AssimpImport.hpp
    Format/AssimpImport.cpp
    Format/ZipperArchiveImport.hpp
    Format/ZipperArchiveImport.cpp
	Format/AssimpModel.cpp
    Format/AssimpModel.hpp
    TexturePainting.hpp
    TexturePainting.cpp
    Win10ModelRepair.hpp
    TextureToColor/TextureToColor.hpp
    TextureToColor/TextureToColor.cpp
    TextureToColor/ColorUtils.hpp
    TextureToColor/ColorUtils.cpp
    TextureToColor/KdTree.hpp
    TextureToColor/KdTree.cpp
    GCode/ThumbnailData.cpp
    GCode/ThumbnailData.hpp
    GCode/CoolingBuffer.cpp
    GCode/CoolingBuffer.hpp
	GCode/FanMover.cpp
    GCode/FanMover.hpp
    GCode/FilamentChangeTopology.cpp
    GCode/FilamentChangeTopology.hpp
    GCode/PrintExecutionPlan.cpp
    GCode/PrintExecutionPlan.hpp
    GCode/PrintExecutionInput.cpp
    GCode/PrintExecutionConflict.cpp
    GCode/PrintExecutionConflict.hpp
    GCode/PrintExecutionModel.cpp
    GCode/PrintExecutionInput.hpp
    GCode/PrintExecutionExport.cpp
    GCode/PostProcessor.cpp
    GCode/PostProcessor.hpp
    GCode/PressureEqualizer.cpp
    GCode/PressureEqualizer.hpp
    GCode/InterestRegion.hpp
    GCode/AppearanceUnderExtrusionAccelRecoveryFilter.cpp
    GCode/AppearanceUnderExtrusionAccelRecoveryFilter.hpp
    GCode/ZaaIntervalProtocol.cpp
    GCode/ZaaIntervalProtocol.hpp
    GCode/PathologicalSegmentAccelFilter.cpp
    GCode/PathologicalSegmentAccelFilter.hpp
    GCode/PathologicalSegmentProbe.cpp
    GCode/PathologicalSegmentProbe.hpp
    GCode/KlipperSim/KlipperTrapQ.cpp
    GCode/KlipperSim/KlipperTrapQ.hpp
    GCode/KlipperSim/KlipperItersolve.cpp
    GCode/KlipperSim/KlipperItersolve.hpp
    GCode/KlipperSim/KlipperStepCompress.cpp
    GCode/KlipperSim/KlipperStepCompress.hpp
    GCode/KlipperSim/KlipperToolhead.cpp
    GCode/KlipperSim/KlipperToolhead.hpp
    GCode/KlipperSim/KlipperSimulationSession.cpp
    GCode/KlipperSim/KlipperSimulationSession.hpp
    GCode/KlipperSim/KlipperGCodeStream.cpp
    GCode/KlipperSim/KlipperGCodeStream.hpp
      GCode/KlipperSim/KlipperOnlineStepGeneration.cpp
      GCode/KlipperSim/KlipperOnlineStepGeneration.hpp
      GCode/KlipperSim/KlipperStreamingEarlyProbe.cpp
      GCode/KlipperSim/KlipperStreamingEarlyProbe.hpp
    GCode/KlipperSim/KlipperExtruderPA.cpp
    GCode/KlipperSim/KlipperExtruderPA.hpp
    GCode/KlipperSim/KlipperSteppersync.cpp
    GCode/KlipperSim/KlipperSteppersync.hpp
    GCode/KlipperSim/KlipperClockSync.cpp
    GCode/KlipperSim/KlipperClockSync.hpp
    GCode/KlipperSim/KlipperMCU.cpp
    GCode/KlipperSim/KlipperMCU.hpp
    GCode/KlipperSim/KlipperStepper.cpp
    GCode/KlipperSim/KlipperStepper.hpp
    GCode/KlipperSim/KlipperHostDispatch.cpp
    GCode/KlipperSim/KlipperHostDispatch.hpp
    GCode/KlipperSim/KlipperDispatchAnalysis.cpp
    GCode/KlipperSim/KlipperDispatchAnalysis.hpp
    GCode/KlipperSim/KlipperSimMain.cpp
    GCode/KlipperSim/KlipperSimMain.hpp
    GCode/PrintExtents.cpp
    GCode/PrintExtents.hpp
    GCode/RetractWhenCrossingPerimeters.cpp
    GCode/RetractWhenCrossingPerimeters.hpp
    GCode/SmallAreaInfillFlowCompensator.cpp
    GCode/SmallAreaInfillFlowCompensator.hpp
    GCode/SpiralVase.cpp
    GCode/SpiralVase.hpp
    GCode/SeamPlacer.cpp
    GCode/SeamPlacer.hpp
    GCode/ToolOrdering.cpp
    GCode/ToolOrdering.hpp
    GCode/WipeTower.cpp
    GCode/WipeTower.hpp
    GCode/WipeTower2.cpp
    GCode/WipeTower2.hpp
    GCode/GCodeProcessor.cpp
    GCode/GCodeProcessor.hpp
    GCode/GCodeExportBuffer.cpp
    GCode/GCodeExportBuffer.hpp
    GCode/GCodeExportWriteTask.cpp
    GCode/GCodeExportWriteTask.hpp
    GCode/AvoidCrossingPerimeters.cpp
    GCode/AvoidCrossingPerimeters.hpp
    GCode/ExtrusionProcessor.hpp
    GCode/ConflictChecker.cpp
    GCode/ConflictChecker.hpp
	GCode/SmoothSpeedAndAcc.cpp
    GCode/SmoothSpeedAndAcc.hpp
    GCode/Smoothing.cpp
    GCode/Smoothing.hpp
    GCode.cpp
    GCode.hpp
    GCodeReader.cpp
    GCodeReader.hpp
    # GCodeSender.cpp
    # GCodeSender.hpp
    GCodeWriter.cpp
    GCodeWriter.hpp
    RetractConfigTrace.hpp
    Geometry.cpp
    Geometry.hpp
	Geometry/ArcWelder.cpp
    Geometry/ArcWelder.hpp
    Geometry/Bicubic.hpp
    Geometry/Circle.cpp
    Geometry/Circle.hpp
    Geometry/ConvexHull.cpp
    Geometry/ConvexHull.hpp
    Geometry/Curves.hpp
    Geometry/MedialAxis.cpp
    Geometry/MedialAxis.hpp
	Geometry/Voronoi.cpp
    Geometry/Voronoi.hpp
    Geometry/VoronoiOffset.cpp
    Geometry/VoronoiOffset.hpp
	Geometry/VoronoiUtils.hpp
    Geometry/VoronoiUtils.cpp
    Geometry/VoronoiUtilsCgal.cpp
    Geometry/VoronoiUtilsCgal.hpp
    Geometry/VoronoiVisualUtils.hpp
    Int128.hpp
    KDTreeIndirect.hpp
    Layer.cpp
    Layer.hpp
    LayerRegion.cpp
    libslic3r.h
    libslic3r.cpp
    Line.cpp
    Line.hpp
    BlacklistedLibraryCheck.cpp
    BlacklistedLibraryCheck.hpp
    LocalesUtils.cpp
    LocalesUtils.hpp
    CutUtils.cpp
    CutUtils.hpp
    PaintReproject.cpp
    PaintReproject.hpp
    ModelCommon.cpp
    ModelCommon.hpp
    Model.cpp
    Model.hpp
    ModelObject.cpp
    ModelObject.hpp
    ModelVolume.cpp
    ModelVolume.hpp
    ModelInstance.cpp
    ModelInstance.hpp
    ModelWipeTower.cpp
    ModelWipeTower.hpp
    ModelArrange.hpp
    ModelArrange.cpp
    MultiMaterialSegmentation.cpp
    MultiMaterialSegmentation.hpp
    Measure.hpp
    Measure.cpp
    MeasureUtils.hpp
    CustomGCode.cpp
    CustomGCode.hpp
    Arrange.hpp
    Arrange.cpp
    NormalUtils.cpp
    NormalUtils.hpp
    ObjColorUtils.hpp
    Orient.hpp
    Orient.cpp
    MultiPoint.cpp
    MultiPoint.hpp
    MutablePriorityQueue.hpp
    NanoSVG.cpp
    NSVGUtils.cpp
    NSVGUtils.hpp
    MaterialListManager.cpp
    MaterialListManager.hpp
    ObjectID.cpp
    ObjectID.hpp
    OverhangDetector.hpp
    OverhangDetector.cpp
    OverhangOptimization.cpp
    OverhangOptimization.hpp
	ParameterUtils.cpp
    ParameterUtils.hpp
    PerimeterGenerator.cpp
    PerimeterGenerator.hpp
    PlaceholderParser.cpp
    PlaceholderParser.hpp
    Platform.cpp
    Platform.hpp
    Point.cpp
    Point.hpp
    Polygon.cpp
    Polygon.hpp
    MutablePolygon.cpp
    MutablePolygon.hpp
    PolygonTrimmer.cpp
    PolygonTrimmer.hpp
    Polyline.cpp
    Polyline.hpp
    LegacyK3Project.cpp
    LegacyK3Project.hpp
    NozzlePreset.hpp
    Preset.cpp
    Preset.hpp
    PresetBundle.cpp
    PresetBundle.hpp
    PresetConfigCache.cpp
    PresetConfigCache.hpp
    ProjectTask.cpp
    ProjectTask.hpp
    PrincipalComponents2D.hpp
    PrincipalComponents2D.cpp
    AppConfig.cpp
    AppConfig.hpp
    DeviceAddUtils.hpp
    PrinterCover.hpp
    Print.cpp
    PrintFilamentCompatibility.cpp
    PrintFilamentUsage.cpp
    Print.hpp
    PrintApply.cpp
    PrintBase.cpp
    PrintBase.hpp
    PrintConfig.cpp
    PrintConfig.hpp
    PrintObject.cpp
    VariableSection.cpp
    VariableSection.hpp
    PrintObjectSlice.cpp
    IndependentIslandAnalysis.cpp
    IndependentIslandAnalysis.hpp
    SupportRiskAnalysis.cpp
    SupportRiskAnalysis.hpp
    SupportRiskSnapshot.cpp
    PrintRegion.cpp
    PNGReadWrite.hpp
    PNGReadWrite.cpp
    QuadricEdgeCollapse.cpp
    QuadricEdgeCollapse.hpp
    Semver.cpp
    ShortEdgeCollapse.cpp
    ShortEdgeCollapse.hpp
    ShortestPath.cpp
    ShortestPath.hpp
    Diagnostics/Session.cpp
    Diagnostics/Session.hpp
    Diagnostics/Fingerprint.cpp
    Diagnostics/Fingerprint.hpp
    Diagnostics/LayerModuleFingerprint.cpp
    Diagnostics/LayerModuleFingerprint.hpp
    Diagnostics/Hasher.cpp
    Diagnostics/Hasher.hpp
    Diagnostics/Performance.cpp
    Diagnostics/Performance.hpp
    Diagnostics/Plot.cpp
    Diagnostics/Plot.hpp
    Diagnostics/Report.cpp
    Diagnostics/Report.hpp
    SLAPrint.cpp
    SLAPrintSteps.cpp
    SLAPrintSteps.hpp
    SLAPrint.hpp
    Slicing.cpp
    Slicing.hpp
    SlicesToTriangleMesh.hpp
    SlicesToTriangleMesh.cpp
    SlicingAdaptive.cpp
    SlicingAdaptive.hpp
    #Support/SupportCommon.cpp
    #Support/SupportCommon.hpp
    #Support/SupportDebug.cpp
    #Support/SupportDebug.hpp
    #Support/SupportLayer.hpp
    # Support/SupportMaterial.cpp
    # Support/SupportMaterial.hpp
    #Support/SupportParameters.cpp
    #Support/SupportParameters.hpp
    #Support/OrganicSupport.cpp
    #Support/OrganicSupport.hpp
    #Support/TreeSupport.cpp
    #Support/TreeSupport.hpp
    #Support/TreeSupportCommon.cpp
    #Support/TreeSupportCommon.hpp
    #Support/TreeModelVolumes.cpp
    #Support/TreeModelVolumes.hpp
    #SupportMaterial.cpp
    #SupportMaterial.hpp
	support_new/SupportCommon.cpp
	support_new/SupportCommon.hpp
	support_new/SupportLayer.hpp
	support_new/SupportMaterial.cpp
	support_new/SupportMaterial.hpp
	support_new/SupportParameters.hpp
	support_new/TreeModelVolumes.cpp
	support_new/TreeModelVolumes.hpp
	support_new/TreeSupport.cpp
	support_new/TreeSupport.hpp
	support_new/TreeSupport3D.cpp
	support_new/TreeSupport3D.hpp
	support_new/TreeSupportCommon.hpp
    support_new/KMeansClustering.cpp
	support_new/KMeansClustering.hpp
	support_new/OrganicSupportValidation.cpp
	support_new/OrganicSupportValidation.hpp
	
	
	filament_mixer.cpp
	filament_mixer.h
	filament_mixer_model.h
	MixedFilament.cpp
	MixedFilament.hpp
	ColorDecomposeRecipe.cpp
	ColorDecomposeRecipe.hpp
	ColorDecomposeKM.cpp
	ColorDecomposeKM.hpp
    ImageProjectionCore.cpp
    ImageProjectionCore.hpp
    ImageMapRawFilamentOffsetAtlas.cpp
    ImageMapRawFilamentOffsetAtlas.hpp
    ImageProjectionRawAtlas.cpp
    ImageProjectionRawAtlas.hpp
    SurfaceColorData.cpp
    SurfaceColorData.hpp
    TextureMapping.cpp
    TextureMapping.hpp
    TextureMappingExterior.hpp
    TextureMappingOffset.cpp
    TextureMappingOffset.hpp
    TextureMappingLineWidthGeometry.cpp
    TextureMappingLineWidthGeometry.hpp
    TextureMappingSurfaceSampler.cpp
    TextureMappingSurfaceSampler.hpp
    TextureMappingTargetColor.cpp
    TextureMappingTargetColor.hpp
    VirtualFilamentResolver.cpp
    VirtualFilamentResolver.hpp
    FilamentManagerInitialization.cpp
    FilamentManagerInitialization.hpp
    PrincipalComponents2D.cpp
    PrincipalComponents2D.hpp
    #SupportSpotsGenerator.cpp
    #SupportSpotsGenerator.hpp
    #TreeSupport.hpp 
    #TreeSupport.cpp
    MinimumSpanningTree.hpp
    MinimumSpanningTree.cpp
    Surface.cpp
    Surface.hpp
    SurfaceCollection.cpp
    SurfaceCollection.hpp
    SurfaceMesh.hpp
    SVG.cpp
    SVG.hpp
    Technologies.hpp
    Tesselate.cpp
    Tesselate.hpp
    TextConfiguration.hpp
    TriangleMesh.cpp
    TriangleMesh.hpp
    TriangleMeshSlicer.cpp
    TriangleMeshSlicer.hpp
    MeshSplitImpl.hpp
    TriangulateWall.hpp
    TriangulateWall.cpp
    utils.cpp
    Utils.hpp
    Time.cpp
    Time.hpp
    Timer.cpp
    Timer.hpp
    Thread.cpp
    Thread.hpp
    PaintProfiling.hpp
    TriangleSelector.cpp
    TriangleSelector.hpp
    TriangleSetSampling.cpp
    TriangleSetSampling.hpp
    MTUtils.hpp
    VariableWidth.cpp
    VariableWidth.hpp
    Zipper.hpp
    Zipper.cpp
    MinAreaBoundingBox.hpp
    MinAreaBoundingBox.cpp
    miniz_extension.hpp
    miniz_extension.cpp
    MarchingSquares.hpp
    Execution/Execution.hpp
    Execution/ExecutionSeq.hpp
    Execution/ExecutionTBB.hpp
    Optimize/Optimizer.hpp
    Optimize/NLoptOptimizer.hpp
    Optimize/BruteforceOptimizer.hpp
    SLA/Pad.hpp
    SLA/Pad.cpp
    SLA/SupportTreeBuilder.hpp
    SLA/SupportTreeMesher.hpp
    SLA/SupportTreeMesher.cpp
    SLA/SupportTreeBuildsteps.hpp
    SLA/SupportTreeBuildsteps.cpp
    SLA/SupportTreeBuilder.cpp
    SLA/Concurrency.hpp
    SLA/SupportTree.hpp
    SLA/SupportTree.cpp
#    SLA/SupportTreeIGL.cpp
    SLA/Rotfinder.hpp
    SLA/Rotfinder.cpp
    SLA/BoostAdapter.hpp
    SLA/SpatIndex.hpp
    SLA/SpatIndex.cpp
    SLA/RasterBase.hpp
    SLA/RasterBase.cpp
    SLA/AGGRaster.hpp
    SLA/RasterToPolygons.hpp
    SLA/RasterToPolygons.cpp
    SLA/ConcaveHull.hpp
    SLA/ConcaveHull.cpp
    SLA/Hollowing.hpp
    SLA/Hollowing.cpp
    SLA/JobController.hpp
    SLA/SupportPoint.hpp
    SLA/SupportPointGenerator.hpp
    SLA/SupportPointGenerator.cpp
    SLA/IndexedMesh.hpp
    SLA/IndexedMesh.cpp
    SLA/Clustering.hpp
    SLA/Clustering.cpp
    SLA/ReprojectPointsOnMesh.hpp
    Arachne/BeadingStrategy/BeadingStrategy.hpp
    Arachne/BeadingStrategy/BeadingStrategy.cpp
    Arachne/BeadingStrategy/BeadingStrategyFactory.hpp
    Arachne/BeadingStrategy/BeadingStrategyFactory.cpp
    Arachne/BeadingStrategy/DistributedBeadingStrategy.hpp
    Arachne/BeadingStrategy/DistributedBeadingStrategy.cpp
    Arachne/BeadingStrategy/LimitedBeadingStrategy.hpp
    Arachne/BeadingStrategy/LimitedBeadingStrategy.cpp
    Arachne/BeadingStrategy/OuterWallInsetBeadingStrategy.hpp
    Arachne/BeadingStrategy/OuterWallInsetBeadingStrategy.cpp
    Arachne/BeadingStrategy/RedistributeBeadingStrategy.hpp
    Arachne/BeadingStrategy/RedistributeBeadingStrategy.cpp
    Arachne/BeadingStrategy/WideningBeadingStrategy.hpp
    Arachne/BeadingStrategy/WideningBeadingStrategy.cpp
    Arachne/utils/ExtrusionJunction.hpp
    #Arachne/utils/ExtrusionJunction.cpp
    Arachne/utils/ExtrusionLine.hpp
    Arachne/utils/ExtrusionLine.cpp
    Arachne/utils/HalfEdge.hpp
    Arachne/utils/HalfEdgeGraph.hpp
    Arachne/utils/HalfEdgeNode.hpp
    Arachne/utils/SparseGrid.hpp
    Arachne/utils/SparsePointGrid.hpp
    Arachne/utils/SparseLineGrid.hpp
    Arachne/utils/SquareGrid.hpp
    Arachne/utils/SquareGrid.cpp
    Arachne/utils/PolygonsPointIndex.hpp
    Arachne/utils/PolygonsSegmentIndex.hpp
    Arachne/utils/PolylineStitcher.hpp
    Arachne/utils/PolylineStitcher.cpp
    Arachne/SkeletalTrapezoidation.hpp
    Arachne/SkeletalTrapezoidation.cpp
    Arachne/SkeletalTrapezoidationEdge.hpp
    Arachne/SkeletalTrapezoidationGraph.hpp
    Arachne/SkeletalTrapezoidationGraph.cpp
    Arachne/SkeletalTrapezoidationJoint.hpp
    Arachne/WallToolPaths.hpp
    Arachne/WallToolPaths.cpp
    Shape/TextShape.hpp
    Shape/TextShape.cpp
    calib.hpp
    calib.cpp
	GCode/Thumbnails.cpp
	GCode/Thumbnails.hpp
    Feature/FuzzySkin/FuzzySkin.cpp
    Feature/FuzzySkin/FuzzySkin.hpp
	Feature/Interlocking/InterlockingGenerator.hpp
    Feature/Interlocking/InterlockingGenerator.cpp
	Feature/Interlocking/VoxelUtils.hpp
    Feature/Interlocking/VoxelUtils.cpp
    GlobalConfig.cpp
    GlobalConfig.hpp
)
list(APPEND lisbslic3r_sources
    common_header/common_header.h
    common_header/common_header.cpp
)

list(APPEND lisbslic3r_sources
    AssemblyModelSupport.cpp
    AssemblyModelSupport.hpp
    AssemblyModelSync.cpp
    Format/AssemblyStepsJson.cpp
    Format/AssemblyStepsJson.hpp
    Format/AssemblyTreeJson.cpp
    Format/AssemblyTreeJson.hpp
)

if(WIN32)
    list(APPEND lisbslic3r_sources
        baseline.hpp
        baseline.cpp
        baselineorcinput.hpp
        baselineorcinput.cpp
        UnittestFlow.cpp
        UnittestFlow.hpp
        AutomationMgr.hpp
        AutomationMgr.cpp
    )
endif()

if (APPLE)
    list(APPEND lisbslic3r_sources
			MacUtils.mm
            Format/ModelIO.hpp
            Format/ModelIO.mm
        )
endif ()

include(creality.cmake)

# Exact Orca ImageMap color prediction backends. Keep the large Pigment
# Painter LUT isolated from the core target/PCH while preserving its bytes.
add_library(slic3r_color_mixers STATIC
    ColorMixing/pigment-painter/lut_wide.png.c
    ColorMixing/pigment-painter/pigment_painter_mixer.cpp
    ColorMixing/pigment-painter/pigment_painter_mixer.hpp
    ColorMixing/prusa-fdm-mixer/prusa_fdm_mixer.cpp
    ColorMixing/prusa-fdm-mixer/prusa_fdm_mixer.hpp
)
target_compile_features(slic3r_color_mixers PUBLIC cxx_std_17)
target_link_libraries(slic3r_color_mixers PRIVATE PNG::PNG)
set_property(TARGET slic3r_color_mixers PROPERTY FOLDER "libs")

list(APPEND lisbslic3r_sources ${SURFACE_PAINT_SOURCES})

add_library(libslic3r STATIC ${lisbslic3r_sources} 
    "${CMAKE_CURRENT_BINARY_DIR}/libslic3r_version.h"
    "${CMAKE_CURRENT_BINARY_DIR}/buildinfo.h"
    ${OpenVDBUtils_SOURCES})
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${lisbslic3r_sources})

target_link_libraries(libslic3r slic3r_diagnostics_relwithdebinfo)

if (SLIC3R_STATIC)
    set(CGAL_Boost_USE_STATIC_LIBS ON CACHE BOOL "" FORCE)
endif ()
set(CGAL_DO_NOT_WARN_ABOUT_CMAKE_BUILD_TYPE ON CACHE BOOL "" FORCE)

cmake_policy(PUSH)
cmake_policy(SET CMP0011 NEW)
find_package(CGAL REQUIRED)
find_package(OpenCV REQUIRED core)
cmake_policy(POP)

set(lisbslic3r_cgal_sources    CutSurface.hpp CutSurface.cpp
            IntersectionPoints.hpp IntersectionPoints.cpp
            TryCatchSignal.hpp TryCatchSignal.cpp
            Triangulation.hpp Triangulation.cpp)
if(BUILD_CLOUD_SLICER)
    add_definitions(-DCLOUD_SKIP_MESHBOOLEAN)
else()
    list(APPEND lisbslic3r_cgal_sources MeshBoolean.hpp MeshBoolean.cpp)
endif()    

add_library(libslic3r_cgal STATIC ${lisbslic3r_cgal_sources})

target_include_directories(libslic3r_cgal PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

# Reset compile options of libslic3r_cgal. Despite it being linked privately, CGAL options
# (-frounding-math) still propagate to dependent libs which is not desired.
get_target_property(_cgal_tgt CGAL::CGAL ALIASED_TARGET)
if (NOT TARGET ${_cgal_tgt})
    set (_cgal_tgt CGAL::CGAL)
endif ()
get_target_property(_opts ${_cgal_tgt} INTERFACE_COMPILE_OPTIONS)
if (_opts)
    set(_opts_bad "${_opts}")
    set(_opts_good "${_opts}")
    list(FILTER _opts_bad INCLUDE REGEX frounding-math)
    list(FILTER _opts_good EXCLUDE REGEX frounding-math)
    set_target_properties(${_cgal_tgt} PROPERTIES INTERFACE_COMPILE_OPTIONS "${_opts_good}")
    target_compile_options(libslic3r_cgal PRIVATE "${_opts_bad}")
endif()

target_link_libraries(libslic3r_cgal PRIVATE ${_cgal_tgt} libigl mcut)
if(TARGET cereal::cereal)
    target_link_libraries(libslic3r_cgal PRIVATE cereal::cereal)
endif()

target_link_libraries(libslic3r_cgal PRIVATE tbb_libs)

if (MSVC AND "${CMAKE_SIZEOF_VOID_P}" STREQUAL "4") # 32 bit MSVC workaround
    target_compile_definitions(libslic3r_cgal PRIVATE CGAL_DO_NOT_USE_MPZF)
endif ()

encoding_check(libslic3r)

target_compile_definitions(libslic3r PUBLIC -DUSE_TBB -DTBB_USE_CAPTURED_EXCEPTION=0)
target_include_directories(libslic3r PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} PUBLIC ${CMAKE_CURRENT_BINARY_DIR})
target_include_directories(libslic3r PUBLIC ${EXPAT_INCLUDE_DIRS})
if (MSVC)
    target_compile_definitions(libslic3r PUBLIC XML_STATIC)
endif ()

# Find the OCCT and related libraries
set(OpenCASCADE_DIR "${CMAKE_PREFIX_PATH}/lib/cmake/occt")
find_package(OpenCASCADE REQUIRED)
target_include_directories(libslic3r PUBLIC ${OpenCASCADE_INCLUDE_DIR})

find_package(JPEG REQUIRED)

set(OCCT_LIBS
    TKXDESTEP
    TKSTEP
    TKSTEP209
    TKSTEPAttr
    TKSTEPBase
    TKXCAF
    TKXSBase
    TKVCAF
    TKCAF
    TKLCAF
    TKCDF
    TKV3d
    TKService
    TKMesh
    TKBO
    TKPrim
    TKHLR
    TKShHealing
    TKTopAlgo
    TKGeomAlgo
    TKBRep
    TKGeomBase
    TKG3d
    TKG2d
    TKMath
    TKernel
)

find_package(assimp CONFIG REQUIRED)

target_link_libraries(libslic3r
    libnest2d
    admesh
    slic3r_color_mixers
    cereal::cereal
    libigl
    miniz
    boost_libs
    clipper
    ${EXPAT_LIBRARIES}
    glu-libtess
    qhull
    semver
    tbb_libs
    libslic3r_cgal
    ${CMAKE_DL_LIBS}
    PNG::PNG
    ZLIB::ZLIB
    ${OCCT_LIBS}
    Clipper2
    mcut
    noise::noise
    assimp::assimp
    OpenSSL::SSL
    OpenSSL::Crypto
    JPEG::JPEG
    qoi
    )

if(TARGET opencv_world)
    target_link_libraries(libslic3r opencv_world)
endif()

if(TARGET opencv::opencv)
    target_link_libraries(libslic3r opencv::opencv)
endif()

if(TARGET nowide)
    target_link_libraries(libslic3r nowide)
endif()

target_link_libraries(libslic3r ${_cgal_tgt})

if(TARGET openssl::openssl)
    target_link_libraries(libslic3r_cgal PRIVATE openssl::openssl)
    target_link_libraries(libslic3r openssl::openssl)
endif()

# Dependencies belong to the core library so all executables inherit them.
find_library(CP_TPMS_Gradual cr_tpms_library)
if (CP_TPMS_Gradual)
    target_link_libraries(libslic3r ${CP_TPMS_Gradual})
else()
    set(_msvc_arch "${CMAKE_SYSTEM_PROCESSOR}")
    if (MSVC AND CMAKE_GENERATOR_PLATFORM)
        string(TOUPPER "${CMAKE_GENERATOR_PLATFORM}" _msvc_arch)
    endif()
    if ("${_msvc_arch}" STREQUAL "ARM64")
        message(FATAL_ERROR "Missing Windows ARM64 CR_TPMS library: cr_tpms_library.lib")
    else()
        message(FATAL_ERROR "Missing CR_TPMS library: cr_tpms_library")
    endif()
endif()

# cr_km_recipe: closed-source K-M recipe library.
# The library and header are installed under <prefix>/{lib,include}.
find_library(CP_KM_Recipe cr_km_recipe)
if(NOT CP_KM_Recipe)
    message(FATAL_ERROR "Missing CR_KM_RECIPE library. Build and install dep_CR_KM_RECIPE first.")
endif()
get_filename_component(_cr_km_recipe_libdir "${CP_KM_Recipe}" DIRECTORY)
get_filename_component(_cr_km_recipe_root "${_cr_km_recipe_libdir}" DIRECTORY)
target_include_directories(libslic3r PUBLIC "${_cr_km_recipe_root}/include")
target_compile_definitions(libslic3r PUBLIC CR_CLOSE_STATIC_DEFINE)
target_link_libraries(libslic3r ${CP_KM_Recipe})

find_library(CP_FILLTENSOR_Gradual cr_FillTensor_library)
if (CP_FILLTENSOR_Gradual)
    target_compile_definitions(libslic3r PUBLIC CR_FILLTENSOR_STATIC_DEFINE)
    target_link_libraries(libslic3r ${CP_FILLTENSOR_Gradual})
else()
    set(_msvc_arch "${CMAKE_SYSTEM_PROCESSOR}")
    if (MSVC AND CMAKE_GENERATOR_PLATFORM)
        string(TOUPPER "${CMAKE_GENERATOR_PLATFORM}" _msvc_arch)
    endif()
    if ("${_msvc_arch}" STREQUAL "ARM64")
        message(FATAL_ERROR "Missing Windows ARM64 CR_FILLTENSOR library: cr_FillTensor_library.lib")
    else()
        message(FATAL_ERROR "Missing CR_FILLTENSOR library: cr_FillTensor_library")
    endif()
endif()

if(NOT BUILD_CLOUD_SLICER)
    if(NOT WIN32)
        find_package(Freetype QUIET)
        if(NOT TARGET Freetype::Freetype AND NOT TARGET freetype)
            find_package(freetype CONFIG QUIET)
        endif()
        set(_slic3r_freetype_lib freetype)
        if(TARGET Freetype::Freetype)
            set(_slic3r_freetype_lib Freetype::Freetype)
        elseif(TARGET freetype)
            set(_slic3r_freetype_lib freetype)
        elseif(FREETYPE_LIBRARIES)
            set(_slic3r_freetype_lib ${FREETYPE_LIBRARIES})
        else()
            find_library(SLIC3R_FREETYPE_LIBRARY
                NAMES freetype
                PATHS ${CMAKE_PREFIX_PATH}
                PATH_SUFFIXES lib
                NO_DEFAULT_PATH
            )
            if(SLIC3R_FREETYPE_LIBRARY)
                set(_slic3r_freetype_lib ${SLIC3R_FREETYPE_LIBRARY})
            endif()
        endif()
        target_link_libraries(libslic3r ${_slic3r_freetype_lib})
        if (NOT APPLE)
            execute_process(
                COMMAND bash -c "source /etc/os-release && echo $VERSION_ID"
                OUTPUT_VARIABLE UBUNTU_VERSION
                OUTPUT_STRIP_TRAILING_WHITESPACE
            )
            if(UBUNTU_VERSION STREQUAL "20.04")
                target_link_libraries(libslic3r fontconfig deflate)
            else()
                target_link_libraries(libslic3r fontconfig deflate Lerc)
            endif()
        endif()
    endif()
endif()

if (APPLE)
    find_library(FOUNDATION Foundation REQUIRED)
    find_library(MODELIO ModelIO REQUIRED)
    target_link_libraries(libslic3r ${FOUNDATION} ${MODELIO})
endif ()

if (TARGET openvdb_libs)
    target_link_libraries(libslic3r openvdb_libs)
endif()

if(WIN32)
    target_link_libraries(libslic3r Psapi.lib bcrypt)
endif()

if(SLIC3R_PROFILE)
    target_link_libraries(libslic3r Shiny)
endif()

if (SLIC3R_PCH AND NOT SLIC3R_SYNTAXONLY)
    add_precompiled_header(libslic3r pchheader.hpp FORCEINCLUDE)
endif ()

# Administrative tool uses the exact migration engine and native parser shipped in the GUI.
add_executable(data_directory_migrate EXCLUDE_FROM_ALL ../../tools/data_migration/main.cpp)
target_link_libraries(data_directory_migrate PRIVATE libslic3r)
