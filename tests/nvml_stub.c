/* Minimal fake libnvidia-ml.so.1 used to test the dlopen-based NVML path
 * without an NVIDIA driver installed.  It implements just the subset of the
 * NVML ABI that the collector resolves dynamically.
 *
 * Layout of nvmlPciInfo_t matches the public NVML header (v3):
 *   char busId[32]; unsigned int domain, bus, device, pciDeviceId,
 *   pciSubSystemId; char busIdLegacy[16]; unsigned int
 *   pciDeviceIdLegacy, pciSubSystemIdLegacy;
 */
#include <string.h>

typedef int nvmlReturn_t;
typedef void* nvmlDevice_t;

typedef struct {
    char busId[32];
    unsigned int domain;
    unsigned int bus;
    unsigned int device;
    unsigned int pciDeviceId;
    unsigned int pciSubSystemId;
    char busIdLegacy[16];
    unsigned int pciDeviceIdLegacy;
    unsigned int pciSubSystemIdLegacy;
} nvmlPciInfo_t;

typedef struct {
    unsigned int gpu;
    unsigned int memory;
} nvmlUtilization_t;

typedef struct {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
} nvmlMemory_t;

enum { NVML_SUCCESS = 0, NVML_ERROR_NOT_SUPPORTED = 3 };

static int g_device = 0;

const char* nvmlErrorString(nvmlReturn_t r) {
    return r == NVML_SUCCESS ? "Success" : "Error";
}

nvmlReturn_t nvmlInit_v2(void) { return NVML_SUCCESS; }
nvmlReturn_t nvmlInit(void) { return NVML_SUCCESS; }
nvmlReturn_t nvmlShutdown(void) { return NVML_SUCCESS; }

nvmlReturn_t nvmlDeviceGetCount_v2(unsigned int* count) {
    if (!count) return NVML_ERROR_NOT_SUPPORTED;
    *count = 1;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetHandleByIndex_v2(unsigned int index, nvmlDevice_t* dev) {
    if (index != 0 || !dev) return NVML_ERROR_NOT_SUPPORTED;
    *dev = &g_device;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetName(nvmlDevice_t dev, char* name, unsigned int len) {
    if (!dev || !name || len < 20) return NVML_ERROR_NOT_SUPPORTED;
    strncpy(name, "NVIDIA GeForce RTX 4090", len - 1);
    name[len - 1] = '\0';
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetPciInfo_v3(nvmlDevice_t dev, nvmlPciInfo_t* pci) {
    if (!dev || !pci) return NVML_ERROR_NOT_SUPPORTED;
    memset(pci, 0, sizeof(*pci));
    /* NVML reports an 8-digit domain. */
    strncpy(pci->busId, "00000000:01:00.0", sizeof(pci->busId) - 1);
    pci->domain = 0;
    pci->bus = 1;
    pci->device = 0;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetUtilizationRates(nvmlDevice_t dev, nvmlUtilization_t* u) {
    if (!dev || !u) return NVML_ERROR_NOT_SUPPORTED;
    u->gpu = 37;
    u->memory = 12;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetMemoryInfo(nvmlDevice_t dev, nvmlMemory_t* m) {
    if (!dev || !m) return NVML_ERROR_NOT_SUPPORTED;
    m->total = 24ULL * 1024 * 1024 * 1024;
    m->used = 4ULL * 1024 * 1024 * 1024;
    m->free = m->total - m->used;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetTemperature(nvmlDevice_t dev, unsigned int sensor, unsigned int* temp) {
    (void)sensor;
    if (!dev || !temp) return NVML_ERROR_NOT_SUPPORTED;
    *temp = 63;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetFanSpeed(nvmlDevice_t dev, unsigned int* speed) {
    if (!dev || !speed) return NVML_ERROR_NOT_SUPPORTED;
    *speed = 45;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetClockInfo(nvmlDevice_t dev, unsigned int type, unsigned int* clock) {
    if (!dev || !clock) return NVML_ERROR_NOT_SUPPORTED;
    *clock = (type == 2) ? 10501 : 2520; /* 2 == memory clock */
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetPowerUsage(nvmlDevice_t dev, unsigned int* milliwatts) {
    if (!dev || !milliwatts) return NVML_ERROR_NOT_SUPPORTED;
    *milliwatts = 350000;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetCurrPcieLinkGeneration(nvmlDevice_t dev, unsigned int* gen) {
    if (!dev || !gen) return NVML_ERROR_NOT_SUPPORTED;
    *gen = 4;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetCurrPcieLinkWidth(nvmlDevice_t dev, unsigned int* width) {
    if (!dev || !width) return NVML_ERROR_NOT_SUPPORTED;
    *width = 16;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetMaxPcieLinkGeneration(nvmlDevice_t dev, unsigned int* gen) {
    if (!dev || !gen) return NVML_ERROR_NOT_SUPPORTED;
    *gen = 4;
    return NVML_SUCCESS;
}

nvmlReturn_t nvmlDeviceGetMaxPcieLinkWidth(nvmlDevice_t dev, unsigned int* width) {
    if (!dev || !width) return NVML_ERROR_NOT_SUPPORTED;
    *width = 16;
    return NVML_SUCCESS;
}
