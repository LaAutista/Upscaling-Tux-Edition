// Native Vulkan test (no Wine): a worker thread watches several timeline semaphores with
// vkWaitSemaphores(WAIT_ANY), exactly like Proton's D3D12 shared-fence helper ("signaller_worker") does.
// Each round two queue submissions finish a few microseconds apart, each signalling its own semaphore.
// Measured: how long after the GPU finished the second one does the worker notice it?
//   gpu_pair [rounds] [bytes filled by submission 1] [bytes filled by submission 2] [worker wait timeout ms]
#define _GNU_SOURCE
#include <vulkan/vulkan.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "line %d: %s -> %d\n", __LINE__, #x, r_); exit(2); } } while (0)
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

static VkDevice dev; static VkSemaphore poll_sem, L[2];
static _Atomic uint64_t round_no, worker_done_round; static _Atomic long worker_timeouts, worker_wakes;
static uint64_t timeout_ns; static _Atomic int stop_flag;

static VkSemaphore timeline(void)
{
    VkSemaphoreTypeCreateInfo ty = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE };
    VkSemaphoreCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &ty };
    VkSemaphore s; CHECK(vkCreateSemaphore(dev, &ci, NULL, &s)); return s;
}

static void *worker(void *arg)
{
    (void)arg; uint64_t poll_seen = 0;
    while (!atomic_load(&stop_flag)) {
        uint64_t n = atomic_load(&round_no);
        VkSemaphore sems[3]; uint64_t vals[3]; uint32_t c = 0; int pending = 0;
        sems[c] = poll_sem; vals[c++] = poll_seen + 1;                       // "something changed, look again"
        for (int i = 0; i < 2; ++i) {
            uint64_t v = 0; CHECK(vkGetSemaphoreCounterValue(dev, L[i], &v));
            if (v < n) { sems[c] = L[i]; vals[c++] = n; ++pending; }
        }
        if (!pending) atomic_store(&worker_done_round, n);
        VkSemaphoreWaitInfo wi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .flags = VK_SEMAPHORE_WAIT_ANY_BIT, .semaphoreCount = c, .pSemaphores = sems, .pValues = vals };
        VkResult r;
        while ((r = vkWaitSemaphores(dev, &wi, timeout_ns)) == VK_TIMEOUT) atomic_fetch_add(&worker_timeouts, 1);
        if (r != VK_SUCCESS) { fprintf(stderr, "wait failed %d\n", r); exit(3); }
        atomic_fetch_add(&worker_wakes, 1);
        CHECK(vkGetSemaphoreCounterValue(dev, poll_sem, &poll_seen));
    }
    return NULL;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    long rounds = argc > 1 ? atol(argv[1]) : 20000; VkDeviceSize bytes1 = argc > 2 ? atol(argv[2]) : (64u << 20); VkDeviceSize bytes2 = argc > 3 ? atol(argv[3]) : (256u << 10);
    timeout_ns = (uint64_t)(argc > 4 ? atoi(argv[4]) : 3000) * 1000000ull;
    int poll_main = argc > 5 ? atoi(argv[5]) : 1;   // 0 = the main thread never reads the semaphores itself (nothing but the worker looks at them)
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst; CHECK(vkCreateInstance(&ici, NULL, &inst));
    VkPhysicalDevice pds[8]; uint32_t n = 8; vkEnumeratePhysicalDevices(inst, &n, pds); VkPhysicalDevice pd = pds[0];
    for (uint32_t i = 0; i < n; ++i) { VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pds[i], &p); if (p.vendorID == 0x10DE) { pd = pds[i]; printf("GPU: %s, driver %u.%u.%u\n", p.deviceName, p.driverVersion >> 22, (p.driverVersion >> 14) & 0xff, (p.driverVersion >> 6) & 0xff); } }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
    VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .timelineSemaphore = VK_TRUE };
    VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &f12, .synchronization2 = VK_TRUE };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q };
    CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
    VkQueue queue; vkGetDeviceQueue(dev, 0, 0, &queue);
    VkDeviceSize size = bytes1 > bytes2 ? bytes1 : bytes2;
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkBuffer buf; CHECK(vkCreateBuffer(dev, &bci, NULL, &buf));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, buf, &mr);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp); uint32_t type = 0;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = type };
    VkDeviceMemory mem; CHECK(vkAllocateMemory(dev, &mai, NULL, &mem)); CHECK(vkBindBufferMemory(dev, buf, mem, 0));
    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0 };
    VkCommandPool pool; CHECK(vkCreateCommandPool(dev, &pci, NULL, &pool));
    VkCommandBuffer cb[2]; VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2 };
    CHECK(vkAllocateCommandBuffers(dev, &cai, cb));
    VkDeviceSize sizes[2] = { bytes1, bytes2 };
    for (int i = 0; i < 2; ++i) {
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        CHECK(vkBeginCommandBuffer(cb[i], &bi)); vkCmdFillBuffer(cb[i], buf, 0, sizes[i] & ~3ull, 0x12345678u + i); CHECK(vkEndCommandBuffer(cb[i]));
    }
    poll_sem = timeline(); L[0] = timeline(); L[1] = timeline();
    printf("rounds=%ld fill1=%llu fill2=%llu worker-timeout-ms=%llu main-thread-polls=%d%s\n", rounds, (unsigned long long)bytes1, (unsigned long long)bytes2, (unsigned long long)(timeout_ns / 1000000), poll_main, poll_main ? "" : " (delay is then measured from submit, so it includes the GPU time)");
    pthread_t th; pthread_create(&th, NULL, worker, NULL);

    double worst = 0, sum = 0, gapsum = 0; long over1 = 0, near10 = 0, over100 = 0, over1000 = 0; uint64_t poll_value = 0; double t_start = now_ms();
    long hist[16] = { 0 };
    for (long i = 1; i <= rounds; ++i) {
        atomic_store(&round_no, (uint64_t)i);
        VkSemaphoreSignalInfo kick = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = poll_sem, .value = ++poll_value };
        CHECK(vkSignalSemaphore(dev, &kick));                                 // like Proton when a new operation is registered
        for (int s = 0; s < 2; ++s) {
            VkCommandBufferSubmitInfo ci = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb[s] };
            VkSemaphoreSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = L[s], .value = (uint64_t)i, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT };
            VkSubmitInfo2 sub = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &ci, .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &si };
            CHECK(vkQueueSubmit2(queue, 1, &sub, VK_NULL_HANDLE));
        }
        uint64_t v = 0; double t1 = 0, t2 = now_ms();
        if (poll_main) {
            for (;;) { vkGetSemaphoreCounterValue(dev, L[0], &v); if (v >= (uint64_t)i) { t1 = now_ms(); break; } }
            for (;;) { vkGetSemaphoreCounterValue(dev, L[1], &v); if (v >= (uint64_t)i) { t2 = now_ms(); break; } }
            gapsum += t2 - t1;
        }
        double next_note = 1000;
        while (atomic_load(&worker_done_round) != (uint64_t)i) {
            double w = now_ms() - t2;
            if (w > next_note) { printf("  round %ld: worker still has not noticed after %.0f ms\n", i, w); next_note += 1000; }
        }
        double lat = now_ms() - t2; sum += lat; if (lat > worst) worst = lat;
        int b = lat < 0.25 ? 0 : lat < 1 ? 1 : lat < 5 ? 2 : lat < 9 ? 3 : lat < 12 ? 4 : lat < 100 ? 5 : lat < 1000 ? 6 : 7; ++hist[b];
        if (lat > 1) ++over1;
        if (lat > 9 && lat < 12) ++near10;
        if (lat > 100) ++over100;
        if (lat > 1000) { ++over1000; printf("  round %ld: worker noticed after %.0f ms\n", i, lat); }
        usleep(200 + rand() % 800);                                           // idle a little, like the time between frames
    }
    atomic_store(&stop_flag, 1);
    printf("RESULT rounds=%ld seconds=%.1f gap-between-the-two-completions avg=%.4f ms | worker notice delay avg=%.4f ms worst=%.1f ms\n", rounds, (now_ms() - t_start) / 1e3, gapsum / rounds, sum / rounds, worst);
    printf("       delay histogram: <0.25ms=%ld  0.25-1ms=%ld  1-5ms=%ld  5-9ms=%ld  9-12ms=%ld  12-100ms=%ld  0.1-1s=%ld  >1s=%ld | worker wakes=%ld wait timeouts=%ld\n",
           hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6], hist[7], atomic_load(&worker_wakes), atomic_load(&worker_timeouts));
    fflush(stdout); _exit(0);
}
