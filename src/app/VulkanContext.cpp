#include "VulkanContext.hpp"

#include "core/Log.hpp"
#include "platform/PlatformSurface.hpp"
#include "neurus_bridge/VulkanInterop.hpp"

#include <stdexcept>
#include <algorithm>
#include <set>
#include <cstring>
#include <iostream>

namespace neurus {

#ifdef _DEBUG
	constexpr bool kEnableValidation = true;
#else
	constexpr bool kEnableValidation = false;
#endif

const std::vector<const char*> kValidationLayers = {
	"VK_LAYER_KHRONOS_validation",
};

// The validation branch that installs this callback is `if constexpr`, so a
// build with validation disabled never references it.
[[maybe_unused]] static VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(
	VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
	VkDebugUtilsMessageTypeFlagsEXT,
	const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData,
	void*)
{
	if (messageSeverity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
		std::cerr << "[Vulkan Validation] " << pCallbackData->pMessage << "\n";
	return VK_FALSE;
}


vk::raii::Instance VulkanContext::CreateInstance()
{
	return CreateInstance(Options{});
}

vk::raii::Instance VulkanContext::CreateInstance(const Options& options)
{
	return createInstanceInternal(options, nullptr);
}

static bool supportsExtension(const std::vector<vk::ExtensionProperties>& extensions, const char* name)
{
	return std::any_of(extensions.begin(), extensions.end(), [name](const auto& extension) {
		return std::strcmp(extension.extensionName, name) == 0;
	});
}

vk::raii::Instance VulkanContext::createInstanceInternal(const Options& options, bool* surfaceMaintenance)
{
	// The instance is the only place the API version is requested. 1.4 is what
	// this codebase targets; a loader older than that answers
	// VK_ERROR_INCOMPATIBLE_DRIVER, so fall back to 1.3 rather than fail.
	vk::raii::Context context;

	auto makeInstance = [&](uint32_t apiVersion)
	{
		vk::ApplicationInfo appInfo("Neurus", VK_MAKE_VERSION(0,1,0), "NeurusRenderer",
		                            VK_MAKE_VERSION(0,1,0), apiVersion);
		std::vector<const char*> extensions =
			options.surfaceExtensions ? platform::RequiredInstanceExtensions()
			                          : std::vector<const char*>{};
		if (options.surfaceExtensions && surfaceMaintenance)
		{
			const auto available = context.enumerateInstanceExtensionProperties();
			*surfaceMaintenance = supportsExtension(available, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)
			                   && supportsExtension(available, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
			if (*surfaceMaintenance)
			{
				extensions.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
				extensions.push_back(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
			}
		}
		if constexpr (kEnableValidation)
			extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);

		const vk::InstanceCreateFlags flags =
			options.surfaceExtensions ? platform::InstanceCreateFlags() : vk::InstanceCreateFlags{};
		vk::InstanceCreateInfo createInfo(flags, &appInfo, {}, extensions);

		vk::DebugUtilsMessengerCreateInfoEXT dbg;
		if constexpr (kEnableValidation)
		{
			auto layers = vk::enumerateInstanceLayerProperties();
			bool ok = true;
			for (auto* name : kValidationLayers) {
				bool found = false;
				for (auto& l : layers) { if (!strcmp(name, l.layerName)) { found = true; break; } }
				if (!found) { ok = false; break; }
			}
			if (ok) {
				createInfo.setPEnabledLayerNames(kValidationLayers);
				// The vkhpp overload taking the C typedef is deprecated; the replacement
				// takes the vk-namespace counterpart, which is the same function pointer
				// underneath, so the callback is cast rather than rewritten.
				dbg = vk::DebugUtilsMessengerCreateInfoEXT({},
					vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning | vk::DebugUtilsMessageSeverityFlagBitsEXT::eError,
					vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral | vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation | vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance,
					reinterpret_cast<vk::PFN_DebugUtilsMessengerCallbackEXT>(debugCallback));
				createInfo.setPNext(&dbg);
			} else {
				std::cerr << "[Neurus] Validation layers not available.\n";
			}
		}

		return vk::raii::Instance(context, createInfo);
	};

	try
	{
		return makeInstance(VK_API_VERSION_1_4);
	}
	catch (const vk::IncompatibleDriverError&)
	{
		NEURUS_ERR("[VulkanContext] Loader rejects Vulkan 1.4; retrying with 1.3");
		return makeInstance(VK_API_VERSION_1_3);
	}
}

VulkanContext::VulkanContext()
{
	ctx_instance = std::make_unique<vk::raii::Instance>(
		createInstanceInternal(Options{}, &ctx_surfaceMaintenanceEnabled));
}

VulkanContext::VulkanContext(vk::raii::Instance&& instance)
{
	ctx_instance = std::make_unique<vk::raii::Instance>(std::move(instance));
}

/**
 * @brief Enables the optional core features this application uses, when supported.
 *
 * vkCreateDevice fails with VK_ERROR_FEATURE_NOT_PRESENT if a requested
 * feature is unavailable, so every field is gated on the device's own report.
 * Currently fillModeNonSolid (line polygon mode) and largePoints (point
 * sprites larger than one pixel) are requested. wideLines is deliberately
 * NOT requested - it is unsupported on some backends.
 */
static vk::PhysicalDeviceFeatures selectOptionalFeatures(const vk::raii::PhysicalDevice& pd)
{
	const vk::PhysicalDeviceFeatures supported = pd.getFeatures();

	vk::PhysicalDeviceFeatures enabled;
	enabled.fillModeNonSolid = supported.fillModeNonSolid;
	enabled.largePoints      = supported.largePoints;

	NEURUS_LOG("[VulkanContext] optional features: fillModeNonSolid="
	           << (enabled.fillModeNonSolid ? "on" : "OFF")
	           << ", largePoints=" << (enabled.largePoints ? "on" : "OFF"));

	return enabled;
}

void VulkanContext::InitDevice()
{
	InitDevice(Options{});
}

void VulkanContext::InitDevice(const Options& options)
{
	ctx_physicalDevices = vk::raii::PhysicalDevices(*ctx_instance);
	ctx_selectedDeviceIndex = selectPhysicalDeviceIndex();
	auto& pd = ctx_physicalDevices[ctx_selectedDeviceIndex];
	auto props = pd.getProperties();
	ctx_gpuName = props.deviceName.data();

	NEURUS_LOG("[VulkanContext] " << ctx_gpuName
	           << " | limits.maxPushConstantsSize = "
	           << props.limits.maxPushConstantsSize);

	ctx_graphicsQueueFamily = findGraphicsQueueFamily();
	ctx_transferQueueFamily = findTransferQueueFamily();

	NEURUS_LOG("[VulkanContext] uploads use the graphics queue family "
	           << ctx_transferQueueFamily);

	// One queue on purpose: uploads are synchronous on the render thread, so a
	// second family for them buys no overlap, and the ownership transfers it
	// would need are not recorded anywhere.
	float graphicsPriority = 1.0f;
	std::vector<vk::DeviceQueueCreateInfo> queueCIs;
	queueCIs.push_back(vk::DeviceQueueCreateInfo({}, ctx_graphicsQueueFamily, 1, &graphicsPriority));

	vk::PhysicalDeviceMultiviewFeatures multiviewFeature;
	multiviewFeature.multiview = VK_TRUE;
	vk::PhysicalDeviceDynamicRenderingFeatures dynRendering;
	dynRendering.dynamicRendering = VK_TRUE;
	dynRendering.pNext = &multiviewFeature;

	// Required by any fragment shader that uses `discard`: targeting Vulkan 1.3
	// (SPIR-V 1.6) lowers `discard` to OpDemoteToHelperInvocation, and the bit
	// must still be asked for explicitly - without it vkCreateShaderModule
	// reports VUID-VkShaderModuleCreateInfo-pCode-08740.
	vk::PhysicalDeviceShaderDemoteToHelperInvocationFeatures demote;
	demote.shaderDemoteToHelperInvocation = VK_TRUE;
	demote.pNext = &dynRendering;

	vk::PhysicalDeviceSynchronization2Features sync2;
	sync2.synchronization2 = VK_TRUE;
	sync2.pNext = &demote;

	// Timeline semaphores: the renderer signals one value per submitted frame, so
	// the GPU's progress is a counter any thread can read - core in Vulkan 1.2,
	// hence no extension string. Requested as a standalone feature struct: adding
	// a PhysicalDeviceVulkan12Features next to the standalone
	// DescriptorIndexingFeatures below would include the same feature twice
	// (VUID-VkDeviceCreateInfo-pNext-02830).
	vk::PhysicalDeviceTimelineSemaphoreFeatures timelineSemaphore;
	timelineSemaphore.timelineSemaphore = VK_TRUE;
	timelineSemaphore.pNext = &sync2;

	vk::PhysicalDeviceDescriptorIndexingFeatures descriptorIndexing;
	descriptorIndexing.descriptorBindingPartiallyBound = VK_TRUE;
	descriptorIndexing.pNext = &timelineSemaphore;

	ctx_enabledFeatures = selectOptionalFeatures(pd);
	// A headless device presents nothing, so it must not ask for the swapchain
	// extension (and a server driver need not offer it).
	std::vector<const char*> devExts;
	if (options.swapchain)
	{
		devExts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
	}

	// VK_KHR_portability_subset is required when a profile layer simulates
	// portability (e.g. VP_LUNARG_desktop_baseline): add it when advertised.
	auto availableDevExtensions = pd.enumerateDeviceExtensionProperties();
	ctx_vulkanInterop = bridge::QueryVulkanInterop(static_cast<VkPhysicalDevice>(*pd));
	for (const auto& extension : ctx_vulkanInterop.deviceExtensions)
		devExts.push_back(extension.c_str());
	vk::PhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenance;
	if (options.swapchain && ctx_surfaceMaintenanceEnabled &&
	    supportsExtension(availableDevExtensions, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME))
	{
		const auto features = pd.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceSwapchainMaintenance1FeaturesEXT>();
		if (features.get<vk::PhysicalDeviceSwapchainMaintenance1FeaturesEXT>().swapchainMaintenance1)
		{
			devExts.push_back(VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
			maintenance.swapchainMaintenance1 = VK_TRUE;
			multiviewFeature.pNext = &maintenance;
		}
	}
	for (const auto& ext : availableDevExtensions)
	{
		if (strcmp(ext.extensionName, "VK_KHR_portability_subset") == 0)
		{
			devExts.push_back("VK_KHR_portability_subset");
			break;
		}
	}

	vk::DeviceCreateInfo devCI({}, queueCIs, {}, devExts, &ctx_enabledFeatures, &descriptorIndexing);

	ctx_device = std::make_unique<vk::raii::Device>(pd, devCI);
	ctx_swapchainMaintenanceEnabled = maintenance.swapchainMaintenance1;

	// Get transfer queue handle immediately (does not need present check)
	ctx_transferQueueOwned = std::make_unique<SharedQueue>(
		*ctx_device, ctx_device->getQueue(ctx_transferQueueFamily, 0),
		ctx_transferQueueFamily);
	ctx_transferQueue = ctx_transferQueueOwned.get();
}

void VulkanContext::InitQueue()
{
	// Headless: InitDevice() already selected the graphics family, and there is
	// no surface to check presentation support against.
	const vk::Queue graphicsHandle = ctx_device->getQueue(ctx_graphicsQueueFamily, 0);

	if (graphicsHandle == ctx_transferQueue->Handle())
	{
		ctx_graphicsQueue = ctx_transferQueue;
		NEURUS_LOG("[VulkanContext] graphics and transfer share one VkQueue (one lock)");
		return;
	}

	ctx_graphicsQueueOwned = std::make_unique<SharedQueue>(
		*ctx_device, graphicsHandle, ctx_graphicsQueueFamily);
	ctx_graphicsQueue = ctx_graphicsQueueOwned.get();
	NEURUS_LOG("[VulkanContext] graphics and transfer use separate VkQueues (two locks)");
}

void VulkanContext::InitQueue(const vk::raii::SurfaceKHR& surface)
{
	ctx_graphicsQueueFamily = findGraphicsQueueFamilyWithPresent(surface);
	const vk::Queue graphicsHandle = ctx_device->getQueue(ctx_graphicsQueueFamily, 0);

	// One wrapper per distinct handle: a single-family device (MoltenVK, a
	// desktop-baseline profile) returns the same VkQueue for both families, and
	// a second wrapper would guard that queue with a second mutex - which is the
	// same as no mutex at all. Aliasing keeps one lock for both roles.
	if (graphicsHandle == ctx_transferQueue->Handle())
	{
		ctx_graphicsQueue = ctx_transferQueue;
		NEURUS_LOG("[VulkanContext] graphics and transfer share one VkQueue (one lock)");
		return;
	}

	ctx_graphicsQueueOwned = std::make_unique<SharedQueue>(
		*ctx_device, graphicsHandle, ctx_graphicsQueueFamily);
	ctx_graphicsQueue = ctx_graphicsQueueOwned.get();
	NEURUS_LOG("[VulkanContext] graphics and transfer use separate VkQueues (two locks)");
}

VulkanContext::~VulkanContext() {}

uint32_t VulkanContext::selectPhysicalDeviceIndex()
{
	if (ctx_physicalDevices.empty())
		throw std::runtime_error("No Vulkan-capable GPUs found.");
	for (uint32_t i = 0; i < (uint32_t)ctx_physicalDevices.size(); ++i)
		if (ctx_physicalDevices[i].getProperties().deviceType == vk::PhysicalDeviceType::eDiscreteGpu)
			return i;
	return 0;
}

uint32_t VulkanContext::findGraphicsQueueFamily()
{
	auto& pd = ctx_physicalDevices[ctx_selectedDeviceIndex];
	auto qf = pd.getQueueFamilyProperties();
	for (uint32_t i = 0; i < (uint32_t)qf.size(); ++i)
	{
		if (qf[i].queueFlags & vk::QueueFlagBits::eGraphics)
			return i;
	}
	throw std::runtime_error("No graphics-capable queue family found.");
}

uint32_t VulkanContext::findGraphicsQueueFamilyWithPresent(const vk::raii::SurfaceKHR& surface)
{
	auto& pd = ctx_physicalDevices[ctx_selectedDeviceIndex];
	auto qf = pd.getQueueFamilyProperties();
	for (uint32_t i = 0; i < (uint32_t)qf.size(); ++i)
	{
		if (!(qf[i].queueFlags & vk::QueueFlagBits::eGraphics)) continue;
		if (!pd.getSurfaceSupportKHR(i, *surface)) continue;
		return i;
	}
	throw std::runtime_error("No queue family with graphics + present.");
}

// ---------------------------------------------------------------------------
// findTransferQueueFamily
// ---------------------------------------------------------------------------

/**
 * @brief The queue family uploads go through: the graphics family, always.
 *
 * Uploads run synchronously on the render thread, so a second queue buys no
 * overlap: the copy is submitted and waited on inside the frame it belongs to,
 * and the command buffer that consumes its result records graphics work. The
 * separate-family path would also be wrong on its own terms - the images it
 * writes are eExclusive with no queue-family ownership transfer recorded, and
 * the upload barriers name fragment-shader stages a compute-only queue lacks.
 */
uint32_t VulkanContext::findTransferQueueFamily()
{
	return ctx_graphicsQueueFamily;
}

} // namespace neurus
