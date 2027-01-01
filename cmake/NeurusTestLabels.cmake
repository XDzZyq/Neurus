# CTest includes this after Google Test discovers both executables.
# The layer identifies the subsystem under test. See docs/build/test.md for
# the four severity levels and examples of selecting tests.

function(neurus_test_labels layer severity)
	foreach(key IN LISTS ARGN)
		set("labels_${key}" "Layer::${layer};Severity::${severity}" PARENT_SCOPE)
	endforeach()
endfunction()

# Suite defaults, shared by the full and CPU-only executables.
neurus_test_labels(Application Medium AppArgs PreferencesTest)
neurus_test_labels(Application High SessionCommand VulkanContextTest)
neurus_test_labels(Asset Medium ImageDataTest MeshDataTest CPUPorts ShaderDataSourceTest
	UIComponentRoundtrip)
neurus_test_labels(Asset High CPUGraphValidation DefaultProject GraphComponent
	NeuralManifest RenderGraphData RenderGraphDocument SerializeOptional
	ShaderDataPersistence ShaderInterface ShaderGraphDataTest ProjectExportsTest
	ResourceImportTest)
neurus_test_labels(Asset Medium AssetPathTest)
neurus_test_labels(Asset Critical ProjectRoundtrip ProjectSaveTest)
neurus_test_labels(CLI Medium CliParse ProcessLaunchTest TerminalBinding CliPluginDiscovery)
neurus_test_labels(Command Medium CommandDispatcher CommandJson CommandTypes CommandDependencies)
neurus_test_labels(Core Low LogBufferTest)
neurus_test_labels(Core Medium PresetTest ResourceNameRegistry ResourceTypeIndex
	SelectionsTest)
neurus_test_labels(Core High GraphClone NodeClone GraphMorphism GraphMultiMorphism GraphTest NodeTest ResourceManagerTest UIDTest)
neurus_test_labels(Editor Medium CameraControllerTest DebugDrawBuilder DebugDrawList
	DebugPropertyTest EditorOverlayRedraw EditorViewport EditorViewportTest
	GizmoDrawBuilderTest GizmoMath InputTest ObjectControllerTest RenderConfigControllerTest
	OptionalRenderConfigControllerTest SceneControllerTest TransformGizmoControllerTest
	TransformGizmoTest ViewportCameraTest)
neurus_test_labels(Editor High EditorCommandAdapterTest EditorRenderGraph EditorProjectExports
	EditorSceneLifecycleTest EventBusTyped NeuralCompileOperation NeuralShaderGraph
	OperationLifecycle OperationManagerTest OperationSerializationTest
	OptionalConfigPersistence PassShaderEditing ScriptControllerTest ShaderControllerTest
	ShaderCreateTest ShaderCreateUndoTest ShaderControllerGraphPorts TypedEventQueueTest
	TypedEventQueueExpandedTest)
neurus_test_labels(Editor Critical EditorSceneReference)
neurus_test_labels(IPC High Frame IpcRoundtripTest SessionRegistryTest)
neurus_test_labels(IPC Critical SessionNameValidation)
neurus_test_labels(Platform Medium PlatformPathsTest PlatformSystemTest ProcessMac)
neurus_test_labels(Platform High ProcessCaptureTest)
neurus_test_labels(Script High PluginEntry)
neurus_test_labels(Application High PluginDiscovery PluginLifecycleTest)
neurus_test_labels(Asset High PluginCatalogTest)
neurus_test_labels(Renderer Medium BufferLayoutTest DataResources DebugPassTest
	DescriptorSetLayoutBuilderTest GizmoPassTest GraphAccessMapping HaltonSequenceTest MaterialTest
	MeshRenderTest OverlayBlendTest PassCountersTest PassTypeTest RenderContextSettings
	ResourceTag ShadowAlphaTest TextureTest)
neurus_test_labels(Renderer High ArrayBufferGPUTest BufferGPUTest BufferTest
	DescriptorManagerTest FrameMailboxTest FXAATest GeometryPassTest
	DataResourcesTest GeometryPipelineWarmTest GraphAccessDeviceTest GraphBarrierPlanner GraphUploaderTest IBLConversionTest IBLRenderTest ImageTest
	LightingPassTest ModelRenderTest MultiLightShadowTest NeuralPassAccessTest NullScenePassTest
	OffscreenRenderTest PassBindings PassFactoryTest PickPixelTest RenderCacheResourcesTest
	RenderCacheTest RenderGraphBarrierExecutionTest RenderGraphExecutionPlanTest RenderGraphParallelTest RenderGraphPipelineTest RenderGraphTest RenderRequestExecutorTest
	RenderRequestProcessorTest RenderRequestQueueTest RenderThreadTest SceneWiringTest
	ScreenshotTest ShaderReflection ShadowCubemapTest ShadowIntensityTest SharedQueueTest
	SSAOTest SunShadowDepthTest SunShadowIntensityTest SyncObjectsDeviceTest
	TimelineSemaphoreTest)
neurus_test_labels(Renderer Critical DeferredShadingTest)
neurus_test_labels(RenderAPI High RenderFrameSnapshotTest RenderRequestValues)
neurus_test_labels(Scene Medium Camera DebugLine DebugPoints Light Mesh ObjectIDTest
	SceneTest SceneConstAccessTest SpriteTest Transform Transform3D)
neurus_test_labels(Scene High SceneCameraActivation SceneIntegrationTest)
neurus_test_labels(Scene Critical SceneSerialize)
neurus_test_labels(Script Low ScriptConsoleBuffer)
neurus_test_labels(Script Medium ScriptBindings ScriptPreload ScriptContextShape)
neurus_test_labels(Script High ScriptEditorWrites ScriptEngine ScriptGraphTest
	ScriptHotReload ScriptShader ScriptWrites ScriptGraphAssets ScriptGraphBindings
	NeuralExecutor)
neurus_test_labels(Script Critical ScriptFileRoundTripTest ScriptIsolation ScriptSandbox)
neurus_test_labels(Shader Medium ShaderParserTest ShaderPorts ShaderUnitImport)
neurus_test_labels(Shader High BuiltInRenderDataTest ShaderAstBackendTest ShaderGraphTranslatorTest ShaderGraphTypesTest)
neurus_test_labels(UI Low CodeHighlighterPython I18nTest LogFilterProxyTest LogModelTest
	POCatalogTest ScalarSliderModel)
neurus_test_labels(UI Medium AppearanceTest ThemeTest WidgetThemeTest DebugPropertiesTest DockIdentityTest FloatingWindowTest GraphGestureTest NodeEditorPanelTest
	PreferencesDialogTest RenderConfigPanelModel RunScriptMenu ScriptConsolePanelTest
	UIContextSettings UIContextShape UIEventsScript UIEventsTest ViewportTest)
neurus_test_labels(UI High LayoutRestoreTest ShaderComputationEditorTest ShaderEditorPanelTest ShaderEditorPanelViewTest)
neurus_test_labels(Editor High ActiveShaderTest)

# Individual contracts whose owning layer or regression impact differs.
neurus_test_labels(Application Critical SessionCommand.DirtySessionStaysOpenUntilSaved
	SessionCommand.OpeningAProjectRequiresACleanStateOrForce
	SessionCommand.ReplacingADirtyProjectRequiresForce)
neurus_test_labels(Application Medium
	SerializeOptional.PreferencesCorruptFileKeepsLiveValues
	SerializeOptional.PreferencesKeepsPresentKeyWhenOtherAbsent
	SerializeOptional.PreferencesWithNoKnownKeyIsOkWithDefaults)
neurus_test_labels(Asset Critical
	GraphComponent.CorruptFirstGraphDoesNotDiscardSiblingResources
	SerializeOptional.ShippedProjectResavesWithEveryOldKey
	ShaderDataPersistence.PackageComputeSourceEmbedsIncludesAndSurvivesPackageRemoval
	ShaderDataPersistence.MalformedShaderEntryFailsTheProjectOpen
	ShaderDataPersistence.SavingLiveCompileFailurePreservesEditableSource)
neurus_test_labels(Core Critical ResourceManagerTest.PoolSaveLoadRoundtrip
	ResourceManagerTest.AssetCopyFailureRollsBackFilesAndKeepsSharedReferences)
neurus_test_labels(Editor Critical
	OperationSerializationTest.HistoryComponent_SaveLoad_BothStacks)
neurus_test_labels(IPC Critical IpcRoundtripTest.NoResponseBeforeTheMainThreadDrains
	IpcRoundtripTest.WrongTokenIsUnauthorizedAndExecutorNeverRuns
	SessionRegistryTest.RegistryEntryIsOwnerOnly)
neurus_test_labels(Platform Medium ProcessLaunchTest.ExitedChildIsNotAlive
	ProcessLaunchTest.SpawningANonExecutableFails)
neurus_test_labels(Renderer Critical
	FrameMailboxTest.RequestStop_WakesAnAcquireThatIsAlreadyBlocked
	OffscreenRenderTest.DrawsAndCapturesWithoutASurface
	RenderGraphPipelineTest.DefaultDocumentCompilesAndDraws
	RenderRequestExecutorTest.HeldEnvironmentTable_KeepsTheReplacedEnvironmentAlive
	RenderThreadTest.AnExceptionInDrawFrameEndsTheLoopAndBreaksPendingPromises
	RenderThreadTest.ControlsNeverRunWhileAFrameIsBeingDrawn)
neurus_test_labels(Script High ScriptBindings.PoolCollectionsListDeferredRecords)
neurus_test_labels(Shader High ShaderParserTest.GenerateShader_Idempotent_AllFiles)

function(neurus_resolve_test_labels case_name result)
	string(REGEX MATCH "^[^.]+" suite "${case_name}")
	string(REGEX REPLACE "/[0-9]+$" "" suite "${suite}")
	string(REGEX REPLACE "^.*/" "" suite "${suite}")
	if(DEFINED "labels_${case_name}")
		set(labels "${labels_${case_name}}")
	elseif(DEFINED "labels_${suite}")
		set(labels "${labels_${suite}}")
	else()
		message(FATAL_ERROR "Assign a layer and severity to GoogleTest suite '${suite}' (case '${case_name}') in ${CMAKE_CURRENT_FUNCTION_LIST_FILE}.")
	endif()
	set(${result} "${labels}" PARENT_SCOPE)
endfunction()

foreach(test_name IN LISTS neurus_test_TESTS neurus_cpu_test_TESTS)
	string(REGEX REPLACE "^Neurus\\.(CPU\\.)?" "" case_name "${test_name}")
	neurus_resolve_test_labels("${case_name}" labels)
	set_tests_properties("${test_name}" PROPERTIES LABELS "${labels}")
endforeach()
