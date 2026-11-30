#define NOMINMAX
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

// OpenFG on the Vulkan final image ([FrameGen] OpenFGVulkanFinalImage). Run in a folder holding OptiScaler.dll,
// OptiScaler.ini, an NR runtime, OpenFgRuntime.dll with openfg\ and nvngx_dlssg.dll. A Vulkan window presents a
// sliding block from a thread that never pumps messages; the run goes through steady frames, a resize, a swapchain
// made again at the same size, minimize and restore, and checks that OpenFG's child window shows. The frame counts
// per real frame are in OptiScaler.log (the pacer's "presents/s" lines). No input is sent. Exit code: failed steps.

namespace
{
HWND game = nullptr;
std::atomic<bool> stopRender { false }, recreate { false }, renderFailed { false };
std::atomic<int> frames { 0 };
// "immediate": the game presents without vsync, as Detroit: Become Human was set up
bool immediate = false;
int failures = 0;

void Print(const char* format, auto... values)
{
    SYSTEMTIME now;
    GetLocalTime(&now);
    std::printf("%02u:%02u:%02u.%03u ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    std::printf(format, values...);
    std::printf("\n");
    std::fflush(stdout);
}

void Step(const char* name, bool ok)
{
    Print("%s %s", ok ? "PASS" : "FAIL", name);
    failures += ok ? 0 : 1;
}

// Windows hands the foreground only to the process of the last input: a bare Alt tap makes it this one. OpenFG,
// as XeFG, stops while the game window is in the background.
void Focus()
{
    keybd_event(VK_MENU, 0, 0, 0);
    keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
    SetForegroundWindow(game);
}

LRESULT CALLBACK GameProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_APP)
    {
        DestroyWindow(window);
        PostQuitMessage(0);
        return 0;
    }
    if (message == WM_CLOSE)
        return 0;
    return DefWindowProcW(window, message, wparam, lparam);
}

void Gui(HANDLE ready)
{
    WNDCLASSW type {};
    type.lpfnWndProc = GameProc;
    type.hInstance = GetModuleHandleW(nullptr);
    type.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    type.lpszClassName = L"OptiVulkanOpenFGSmoke";
    RegisterClassW(&type);
    RECT rect { 0, 0, 1280, 720 };
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    game = CreateWindowW(type.lpszClassName, L"Opti Vulkan OpenFG smoke", WS_OVERLAPPEDWINDOW, 40, 40,
                         rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, type.hInstance, nullptr);
    ShowWindow(game, SW_SHOW);
    Focus();
    SetEvent(ready);
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

#define VK_CHECK(call)                                                                                                 \
    do                                                                                                                 \
    {                                                                                                                  \
        const VkResult checked = (call);                                                                               \
        if (checked != VK_SUCCESS)                                                                                     \
        {                                                                                                              \
            Print("render: %s returned %d", #call, (int) checked);                                                     \
            return false;                                                                                              \
        }                                                                                                              \
    } while (false)

struct Renderer
{
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = UINT32_MAX;
    VkSurfaceFormatKHR format {};
    VkSwapchainKHR chain = VK_NULL_HANDLE;
    VkExtent2D extent {};
    std::vector<VkImage> images;
    std::vector<VkSemaphore> acquired, rendered;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer bar = VK_NULL_HANDLE;
    VkDeviceMemory barMemory = VK_NULL_HANDLE;
    uint32_t acquireSlot = 0;
    int position = 0;

    bool Init()
    {
        const char* extensions[] { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
        VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO };
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo instanceInfo { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
        instanceInfo.pApplicationInfo = &app;
        instanceInfo.enabledExtensionCount = 2;
        instanceInfo.ppEnabledExtensionNames = extensions;
        VK_CHECK(vkCreateInstance(&instanceInfo, nullptr, &instance));
        VkWin32SurfaceCreateInfoKHR surfaceInfo { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
        surfaceInfo.hinstance = GetModuleHandleW(nullptr);
        surfaceInfo.hwnd = game;
        VK_CHECK(vkCreateWin32SurfaceKHR(instance, &surfaceInfo, nullptr, &surface));
        uint32_t count = 0;
        VK_CHECK(vkEnumeratePhysicalDevices(instance, &count, nullptr));
        std::vector<VkPhysicalDevice> physicals(count);
        VK_CHECK(vkEnumeratePhysicalDevices(instance, &count, physicals.data()));
        for (auto candidate : physicals)
        {
            uint32_t families = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, nullptr);
            std::vector<VkQueueFamilyProperties> properties(families);
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, properties.data());
            for (uint32_t i = 0; i < families && !physical; ++i)
            {
                VkBool32 present = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(candidate, i, surface, &present);
                if (present && (properties[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
                    physical = candidate, family = i;
            }
        }
        if (!physical)
            return false;
        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queueInfo { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
        queueInfo.queueFamilyIndex = family;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        const char* deviceExtensions[] { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
        VkDeviceCreateInfo deviceInfo { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
        deviceInfo.queueCreateInfoCount = 1;
        deviceInfo.pQueueCreateInfos = &queueInfo;
        deviceInfo.enabledExtensionCount = 1;
        deviceInfo.ppEnabledExtensionNames = deviceExtensions;
        VK_CHECK(vkCreateDevice(physical, &deviceInfo, nullptr, &device));
        vkGetDeviceQueue(device, family, 0, &queue);
        uint32_t formats = 0;
        VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &formats, nullptr));
        std::vector<VkSurfaceFormatKHR> options(formats);
        VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &formats, options.data()));
        format = options[0];
        for (auto option : options)
            if (option.format == VK_FORMAT_B8G8R8A8_UNORM)
                format = option;
        VkCommandPoolCreateInfo poolInfo { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = family;
        VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &pool));
        VkCommandBufferAllocateInfo allocate { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        allocate.commandPool = pool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 1;
        VK_CHECK(vkAllocateCommandBuffers(device, &allocate, &command));
        VkFenceCreateInfo fenceInfo { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VK_CHECK(vkCreateFence(device, &fenceInfo, nullptr, &fence));
        // a white 128x128 block sliding across the frame: real motion for the optical flow
        VkBufferCreateInfo bufferInfo { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bufferInfo.size = 128 * 128 * 4;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VK_CHECK(vkCreateBuffer(device, &bufferInfo, nullptr, &bar));
        VkMemoryRequirements requirements {};
        vkGetBufferMemoryRequirements(device, bar, &requirements);
        VkPhysicalDeviceMemoryProperties memory {};
        vkGetPhysicalDeviceMemoryProperties(physical, &memory);
        VkMemoryAllocateInfo memoryInfo { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        memoryInfo.allocationSize = requirements.size;
        const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
            if ((requirements.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & host) == host)
            {
                memoryInfo.memoryTypeIndex = i;
                break;
            }
        VK_CHECK(vkAllocateMemory(device, &memoryInfo, nullptr, &barMemory));
        VK_CHECK(vkBindBufferMemory(device, bar, barMemory, 0));
        void* mapped = nullptr;
        VK_CHECK(vkMapMemory(device, barMemory, 0, bufferInfo.size, 0, &mapped));
        std::memset(mapped, 0xFF, bufferInfo.size);
        vkUnmapMemory(device, barMemory);
        return true;
    }

    bool Recreate()
    {
        VkSurfaceCapabilitiesKHR caps {};
        VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps));
        if (caps.currentExtent.width == 0 || caps.currentExtent.height == 0)
            return true;
        VK_CHECK(vkDeviceWaitIdle(device));
        VkSwapchainCreateInfoKHR info { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
        info.surface = surface;
        info.minImageCount = std::max(caps.minImageCount, 3u);
        if (caps.maxImageCount)
            info.minImageCount = std::min(info.minImageCount, caps.maxImageCount);
        info.imageFormat = format.format;
        info.imageColorSpace = format.colorSpace;
        info.imageExtent = caps.currentExtent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.preTransform = caps.currentTransform;
        info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        info.presentMode = immediate ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
        info.clipped = VK_TRUE;
        info.oldSwapchain = chain;
        VkSwapchainKHR created = VK_NULL_HANDLE;
        VK_CHECK(vkCreateSwapchainKHR(device, &info, nullptr, &created));
        if (chain)
            vkDestroySwapchainKHR(device, chain, nullptr);
        chain = created;
        extent = caps.currentExtent;
        uint32_t count = 0;
        VK_CHECK(vkGetSwapchainImagesKHR(device, chain, &count, nullptr));
        images.resize(count);
        VK_CHECK(vkGetSwapchainImagesKHR(device, chain, &count, images.data()));
        for (auto s : acquired)
            vkDestroySemaphore(device, s, nullptr);
        for (auto s : rendered)
            vkDestroySemaphore(device, s, nullptr);
        acquired.assign(count + 1, VK_NULL_HANDLE);
        rendered.assign(count, VK_NULL_HANDLE);
        VkSemaphoreCreateInfo semaphoreInfo { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        for (auto& s : acquired)
            VK_CHECK(vkCreateSemaphore(device, &semaphoreInfo, nullptr, &s));
        for (auto& s : rendered)
            VK_CHECK(vkCreateSemaphore(device, &semaphoreInfo, nullptr, &s));
        Print("render: swapchain %ux%u, %u images", extent.width, extent.height, count);
        return true;
    }

    bool Frame()
    {
        VkSurfaceCapabilitiesKHR caps {};
        VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps));
        if (caps.currentExtent.width == 0 || caps.currentExtent.height == 0)
        {
            Sleep(16);
            return true;
        }
        if (!chain || recreate.exchange(false) || caps.currentExtent.width != extent.width ||
            caps.currentExtent.height != extent.height)
            return Recreate();
        VK_CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 5'000'000'000ull));
        const uint32_t slot = acquireSlot++ % acquired.size();
        uint32_t index = 0;
        auto result = vkAcquireNextImageKHR(device, chain, 5'000'000'000ull, acquired[slot], VK_NULL_HANDLE, &index);
        if (result == VK_ERROR_OUT_OF_DATE_KHR)
            return Recreate();
        if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
        {
            Print("render: acquire returned %d", (int) result);
            return false;
        }
        VK_CHECK(vkResetFences(device, 1, &fence));
        VK_CHECK(vkResetCommandBuffer(command, 0));
        VkCommandBufferBeginInfo begin { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(command, &begin));
        VkImageMemoryBarrier barrier { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = images[index];
        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &barrier);
        const VkClearColorValue background { { 0.15f, 0.35f, 0.6f, 1.0f } };
        vkCmdClearColorImage(command, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &background, 1,
                             &barrier.subresourceRange);
        position = (position + 12) % (int(extent.width - 128) / 12 * 12);
        VkBufferImageCopy copy {};
        copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        copy.imageOffset = { position, int(extent.height / 2) - 64, 0 };
        copy.imageExtent = { 128, 128, 1 };
        vkCmdCopyBufferToImage(command, bar, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = 0;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &barrier);
        VK_CHECK(vkEndCommandBuffer(command));
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo submit { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &acquired[slot];
        submit.pWaitDstStageMask = &stage;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &rendered[index];
        VK_CHECK(vkQueueSubmit(queue, 1, &submit, fence));
        VkPresentInfoKHR present { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &rendered[index];
        present.swapchainCount = 1;
        present.pSwapchains = &chain;
        present.pImageIndices = &index;
        result = vkQueuePresentKHR(queue, &present);
        ++frames;
        if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR)
            return Recreate();
        if (result != VK_SUCCESS)
        {
            Print("render: present returned %d", (int) result);
            return false;
        }
        return true;
    }

    void Destroy()
    {
        if (!device)
            return;
        vkDeviceWaitIdle(device);
        for (auto s : acquired)
            vkDestroySemaphore(device, s, nullptr);
        for (auto s : rendered)
            vkDestroySemaphore(device, s, nullptr);
        if (chain)
            vkDestroySwapchainKHR(device, chain, nullptr);
        vkDestroyBuffer(device, bar, nullptr);
        vkFreeMemory(device, barMemory, nullptr);
        vkDestroyFence(device, fence, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroyDevice(device, nullptr);
        vkDestroySurfaceKHR(instance, surface, nullptr);
        vkDestroyInstance(instance, nullptr);
    }
};

bool ChildShown()
{
    const HWND child = FindWindowExW(game, nullptr, L"OptiScalerVulkanXeFG", nullptr);
    return child && IsWindowVisible(child);
}

// Runs `seconds`, then reports the real frame rate of the phase and whether OpenFG's window is up.
void Phase(const char* name, int seconds, bool live = true)
{
    const int before = frames;
    const auto start = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    Print("phase %s: %.1f real frames/s", name, (frames - before) / elapsed);
    Step(name, !renderFailed && (!live || (frames > before && ChildShown())));
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    for (int i = 1; i < argc; ++i)
        immediate |= wcscmp(argv[i], L"immediate") == 0;
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread gui(Gui, ready);
    WaitForSingleObject(ready, INFINITE);
    if (!LoadLibraryW(L"vulkan-1.dll") || !LoadLibraryW(L"OptiScaler.dll"))
    {
        Print("FAIL OptiScaler.dll did not load (%lu)", GetLastError());
        PostMessageW(game, WM_APP, 0, 0);
        gui.join();
        return 100;
    }
    Renderer renderer;
    std::thread render(
        [&]
        {
            if (!renderer.Init())
            {
                renderFailed = true;
                return;
            }
            while (!stopRender)
                if (!renderer.Frame())
                {
                    renderFailed = true;
                    return;
                }
        });

    Phase("warm-up (OpenFG builds)", 20);
    Phase("steady", 10);
    SetWindowPos(game, nullptr, 0, 0, 1616, 939, SWP_NOMOVE | SWP_NOZORDER);
    Phase("resize 1600x900", 10);
    recreate = true;
    Phase("same-size swapchain", 8);
    ShowWindow(game, SW_MINIMIZE);
    Phase("minimized", 4, false);
    ShowWindow(game, SW_RESTORE);
    Focus();
    Phase("restored", 10);

    stopRender = true;
    render.join();
    renderer.Destroy();
    Step("clean shutdown", !renderFailed);
    PostMessageW(game, WM_APP, 0, 0);
    gui.join();
    Print("done, %d failed", failures);
    return failures;
}
