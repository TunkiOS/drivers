// Direct Gen8 / Xe-LP smoke test. No window system, shader API or software path.
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <i915_drm.h>

static int request(int fd, unsigned long op, void *arg) {
    int result;
    do { result = ioctl(fd, op, arg); } while (result < 0 && errno == EINTR);
    return result;
}

static int parameter(int fd, int id, int *out) {
    struct drm_i915_getparam arg = { .param = id, .value = out };
    return request(fd, DRM_IOCTL_I915_GETPARAM, &arg);
}

static void *create(int fd, struct drm_i915_gem_exec_object2 *object) {
    struct drm_i915_gem_create allocation = { .size = 4096 };
    if (request(fd, DRM_IOCTL_I915_GEM_CREATE, &allocation)) return MAP_FAILED;
    object->handle = allocation.handle;
    struct drm_i915_gem_mmap_offset offset = {
        .handle = allocation.handle, .flags = I915_MMAP_OFFSET_WB,
    };
    if (request(fd, DRM_IOCTL_I915_GEM_MMAP_OFFSET, &offset)) return MAP_FAILED;
    return mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset.offset);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s /dev/dri/renderD128\n", argv[0]);
        return 2;
    }
    int fd = open(argv[1], O_RDWR | O_CLOEXEC);
    if (fd < 0) { perror("open"); return 1; }
    int result = 1, id = 0, softpin = 0, llc = 0;
    char driver[32] = {0};
    struct drm_version version = { .name = driver, .name_len = sizeof driver - 1 };
    struct drm_i915_gem_exec_object2 objects[] = {
        { .offset = 0x400000, .flags = EXEC_OBJECT_PINNED | EXEC_OBJECT_WRITE },
        { .offset = 0x200000, .flags = EXEC_OBJECT_PINNED },
    };
    volatile uint32_t *output = MAP_FAILED;
    void *batch = MAP_FAILED;
    if (request(fd, DRM_IOCTL_VERSION, &version)) { perror("DRM version"); goto done; }
    if (strcmp(driver, "i915")) { fprintf(stderr, "Expected i915, got %s\n", driver); goto done; }
    if (parameter(fd, I915_PARAM_CHIPSET_ID, &id) ||
        parameter(fd, I915_PARAM_HAS_EXEC_SOFTPIN, &softpin) ||
        parameter(fd, I915_PARAM_HAS_LLC, &llc)) { perror("i915 getparam"); goto done; }
    printf("i915 8086:%04x softpin=%d LLC=%d\n", id, softpin, llc);
    if ((id != 0x162b && id != 0x46a6) || !softpin || !llc) {
        fprintf(stderr, "Unsupported target or memory model\n");
        goto done;
    }
    output = create(fd, &objects[0]);
    if (output == MAP_FAILED) { perror("output allocation/map"); goto done; }
    batch = create(fd, &objects[1]);
    if (batch == MAP_FAILED) { perror("batch allocation/map"); goto done; }
    const uint32_t marker = 0x544b5000u ^ (uint32_t)id;
    const uint32_t instructions[] = {
        (0x20u << 23) | 2, (uint32_t)objects[0].offset, 0, marker, // MI_STORE_DWORD_IMM
        0x0au << 23, 0, // MI_BATCH_BUFFER_END and padding
    };
    *output = 0;
    memcpy(batch, instructions, sizeof instructions);
    struct drm_i915_gem_execbuffer2 exec = {
        .buffers_ptr = (uintptr_t)objects, .buffer_count = 2,
        .batch_len = sizeof instructions, .flags = I915_EXEC_RENDER | I915_EXEC_NO_RELOC,
    };
    if (request(fd, DRM_IOCTL_I915_GEM_EXECBUFFER2, &exec)) { perror("execbuffer2"); goto done; }
    struct drm_i915_gem_wait wait = { .bo_handle = objects[0].handle, .timeout_ns = 5000000000LL };
    if (request(fd, DRM_IOCTL_I915_GEM_WAIT, &wait)) { perror("GEM wait"); goto done; }
    printf("readback %08" PRIx32 " expected %08" PRIx32 "\n", *output, marker);
    result = *output != marker;
done:
    if (batch != MAP_FAILED) munmap(batch, 4096);
    if (output != MAP_FAILED) munmap((void *)output, 4096);
    close(fd);
    return result;
}
