// Native Vulkan test (no Wine): does a CPU signal of a timeline semaphore on one VkDevice wake a thread that is
// blocked in vkWaitSemaphores on ANOTHER VkDevice which imported the same semaphore (opaque FD)?
// This is the hop Proton's D3D12 shared-fence emulation depends on (win32u signaller_worker).
//   xdev_sem [iterations] [max delay us before the signal] [extra local semaphores in the wait list] [wait timeout ms]
#define _GNU_SOURCE
#include <vulkan/vulkan.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "line %d: %s -> %d\n", __LINE__, #x, r_); exit(2); } } while (0)

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

static VkDevice make_device(VkPhysicalDevice pd)
{
    float prio = 1.0f;
    VkDeviceQueueCreateInfo q = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
    VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .timelineSemaphore = VK_TRUE };
    const char *ext[] = { "VK_KHR_external_semaphore_fd" };
    VkDeviceCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f12, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                              .enabledExtensionCount = 1, .ppEnabledExtensionNames = ext };
    VkDevice d; CHECK(vkCreateDevice(pd, &ci, NULL, &d)); return d;
}

static VkSemaphore timeline(VkDevice d, int exportable)
{
    VkExportSemaphoreCreateInfo ex = { .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT };
    VkSemaphoreTypeCreateInfo ty = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .pNext = exportable ? &ex : NULL, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE };
    VkSemaphoreCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &ty };
    VkSemaphore s; CHECK(vkCreateSemaphore(d, &ci, NULL, &s)); return s;
}

static VkDevice devA, devB; static VkSemaphore semA, semB, localB[8]; static int extra = 1; static uint64_t timeout_ns;
static _Atomic uint64_t want, done; static _Atomic int waiting; static double signal_time; static long timeouts; static _Atomic int stop_flag;

static void *waiter(void *arg)
{
    (void)arg;
    for (;;) {
        uint64_t n; while ((n = atomic_load(&want)) == atomic_load(&done)) { if (atomic_load(&stop_flag)) return NULL; }
        VkSemaphore sems[9]; uint64_t vals[9]; uint32_t c = 0;
        for (int i = 0; i < extra; ++i) { sems[c] = localB[i]; vals[c++] = 1; }      // never signalled, like idle entries in the worker's list
        sems[c] = semB; vals[c++] = n;
        VkSemaphoreWaitInfo wi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .flags = VK_SEMAPHORE_WAIT_ANY_BIT, .semaphoreCount = c, .pSemaphores = sems, .pValues = vals };
        atomic_store(&waiting, 1);
        VkResult r;
        while ((r = vkWaitSemaphores(devB, &wi, timeout_ns)) == VK_TIMEOUT) ++timeouts;
        if (r != VK_SUCCESS) { fprintf(stderr, "wait failed %d\n", r); exit(3); }
        atomic_store(&waiting, 0);
        atomic_store(&done, n);
    }
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    long iterations = argc > 1 ? atol(argv[1]) : 200000; int max_delay_us = argc > 2 ? atoi(argv[2]) : 300;
    extra = argc > 3 ? atoi(argv[3]) : 1; timeout_ns = (uint64_t)(argc > 4 ? atoi(argv[4]) : 3000) * 1000000ull;
    int reverse = argc > 5 ? atoi(argv[5]) : 0;   // 0: the device that CREATED the semaphore signals, the importing device waits. 1: the importer signals, the creator waits.
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst; CHECK(vkCreateInstance(&ici, NULL, &inst));
    VkPhysicalDevice pds[8]; uint32_t n = 8; vkEnumeratePhysicalDevices(inst, &n, pds);
    VkPhysicalDevice pd = pds[0];
    for (uint32_t i = 0; i < n; ++i) { VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pds[i], &p); if (p.vendorID == 0x10DE) { pd = pds[i]; printf("GPU: %s, driver %u.%u.%u\n", p.deviceName, p.driverVersion >> 22, (p.driverVersion >> 14) & 0xff, (p.driverVersion >> 6) & 0xff); } }
    devA = make_device(pd); devB = make_device(pd);
    semA = timeline(devA, 1);
    VkSemaphoreGetFdInfoKHR gi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, .semaphore = semA, .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT };
    PFN_vkGetSemaphoreFdKHR getFd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(devA, "vkGetSemaphoreFdKHR");
    PFN_vkImportSemaphoreFdKHR importFd = (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(devB, "vkImportSemaphoreFdKHR");
    int fd = -1; CHECK(getFd(devA, &gi, &fd));
    semB = timeline(devB, 0);
    VkImportSemaphoreFdInfoKHR ii = { .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR, .semaphore = semB, .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT, .fd = fd };
    CHECK(importFd(devB, &ii));
    if (reverse) { VkDevice td = devA; devA = devB; devB = td; VkSemaphore ts = semA; semA = semB; semB = ts; }   // from here on: A signals, B waits
    for (int i = 0; i < 8; ++i) localB[i] = timeline(devB, 0);
    printf("iterations=%ld max-delay-us=%d extra-local-semaphores=%d wait-timeout-ms=%llu direction=%s\n", iterations, max_delay_us, extra, (unsigned long long)(timeout_ns / 1000000), reverse ? "importer signals, creator waits" : "creator signals, importer waits");

    pthread_t th; pthread_create(&th, NULL, waiter, NULL);
    double worst = 0, sum = 0; long over1 = 0, over100 = 0, over1000 = 0, counter_stale = 0, near10 = 0; double t_start = now_ms();
    for (long i = 1; i <= iterations; ++i) {
        atomic_store(&want, (uint64_t)i);
        while (!atomic_load(&waiting)) ;                                   // waiter is about to block
        if (max_delay_us > 0) usleep(20 + rand() % max_delay_us);            // let it really go to sleep
        VkSemaphoreSignalInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = semA, .value = (uint64_t)i };
        signal_time = now_ms();
        CHECK(vkSignalSemaphore(devA, &si));
        uint64_t seen = 0; vkGetSemaphoreCounterValue(devB, semB, &seen);    // does the other device see the value right away?
        if (seen < (uint64_t)i) ++counter_stale;
        double next_note = 1000;
        while (atomic_load(&done) != (uint64_t)i) {
            double w = now_ms() - signal_time;
            if (w > next_note) { vkGetSemaphoreCounterValue(devB, semB, &seen); printf("  iteration %ld: waiter still asleep after %.0f ms (device B reads value %llu, want %ld)\n", i, w, (unsigned long long)seen, i); fflush(stdout); next_note += 1000; }
        }
        double lat = now_ms() - signal_time; sum += lat; if (lat > worst) worst = lat;
        if (lat > 1) ++over1;
        if (lat > 8.5 && lat < 12.5) ++near10;
        if (lat > 100) ++over100;
        if (lat > 1000) { ++over1000; printf("  iteration %ld: wake-up took %.0f ms\n", i, lat); fflush(stdout); }
    }
    atomic_store(&stop_flag, 1);
    printf("RESULT iterations=%ld seconds=%.1f avg=%.4f ms worst=%.1f ms over1ms=%ld about10ms=%ld over100ms=%ld over1s=%ld wait-timeouts=%ld value-not-yet-visible-on-B=%ld\n",
           iterations, (now_ms() - t_start) / 1e3, sum / iterations, worst, over1, near10, over100, over1000, timeouts, counter_stale);
    fflush(stdout); _exit(0);
}
