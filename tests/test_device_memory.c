#include <kvspace/kvspace_device.h>
#include <kvspace/kvspace_xvalue.h>
#include <cuda.h>
#include <dirent.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define REQUIRE(expression) do { if (!(expression)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expression); exit(1); \
} } while (0)

static const char key[] = "/layers/first";
static const uint64_t length = 32 * 1024 * 1024 + 4;
static const uint8_t attributes[] = {1, 3, 0, 'k', 'e', 'y'};

static void write_value(kvspace_device_mapping_t *mapping, int value) {
    REQUIRE(mapping->length == length);
    REQUIRE(cuMemcpyHtoD((CUdeviceptr)mapping->address + length - sizeof value,
                         &value, sizeof value) == CUDA_SUCCESS);
}

static int read_value(kvspace_device_mapping_t *mapping) {
    int value;
    REQUIRE(cuMemcpyDtoH(&value, (CUdeviceptr)mapping->address + length - sizeof value,
                         sizeof value) == CUDA_SUCCESS);
    return value;
}

static void publish(void *store, int value) {
    kvspace_device_mapping_t *mapping;
    REQUIRE(kvspaceDeviceAllocate(length, &mapping) == KVSPACE_OK);
    write_value(mapping, value);
    REQUIRE(kvspaceDevicePublish(store, key, mapping, attributes, sizeof attributes) == KVSPACE_OK);
    REQUIRE(kvspaceDevicePublish(store, key, mapping, NULL, 0) == KVSPACE_EXISTS);
    REQUIRE(kvspaceDeviceClose(mapping) == KVSPACE_OK);
}

static pid_t launch(char *program, char *location, char *role) {
    int ready[2];
    REQUIRE(pipe(ready) == 0);
    posix_spawn_file_actions_t actions;
    REQUIRE(posix_spawn_file_actions_init(&actions) == 0);
    REQUIRE(posix_spawn_file_actions_addclose(&actions, ready[0]) == 0);
    REQUIRE(posix_spawn_file_actions_adddup2(&actions, ready[1], STDOUT_FILENO) == 0);
    char *arguments[] = {program, location, role, NULL};
    pid_t child;
    REQUIRE(posix_spawn(&child, program, &actions, NULL, arguments, environ) == 0);
    posix_spawn_file_actions_destroy(&actions);
    close(ready[1]);
    char signal;
    REQUIRE(read(ready[0], &signal, 1) == 1 && signal == 'R');
    close(ready[0]);
    return child;
}

static void terminate(pid_t child) {
    REQUIRE(kill(child, SIGKILL) == 0);
    int status;
    REQUIRE(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}

static size_t descriptor_count(void) {
    DIR *directory = opendir("/proc/self/fd");
    REQUIRE(directory);
    size_t count = 0;
    while (readdir(directory))
        ++count;
    closedir(directory);
    return count;
}

static size_t available_memory(void) {
    size_t available, total;
    REQUIRE(cuMemGetInfo(&available, &total) == CUDA_SUCCESS);
    return available;
}

int main(int count, char **arguments) {
    if (count == 3)
        REQUIRE(prctl(PR_SET_PDEATHSIG, SIGKILL) == 0);
    CUdevice device;
    CUcontext context;
    if (cuInit(0) != CUDA_SUCCESS || cuDeviceGet(&device, 0) != CUDA_SUCCESS)
        return 77;
    REQUIRE(cuDevicePrimaryCtxRetain(&context, device) == CUDA_SUCCESS);
    REQUIRE(cuCtxSetCurrent(context) == CUDA_SUCCESS);
    char directory[] = "/tmp/kvspace-device-XXXXXX";
    char location[256];
    if (count == 1) {
        REQUIRE(mkdtemp(directory));
        snprintf(location, sizeof location, "shm://%s/storage", directory);
    } else {
        snprintf(location, sizeof location, "%s", arguments[1]);
    }
    void *store = kvspaceConnect(location);
    REQUIRE(store);
    kvspace_device_mapping_t *mapping, *other;
    if (count == 3) {
        if (strcmp(arguments[2], "producer") == 0) {
            publish(store, 71);
        } else {
            REQUIRE(kvspaceDeviceOpen(store, key, &mapping) == KVSPACE_OK);
            REQUIRE(read_value(mapping) == 41);
            write_value(mapping, 42);
            REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
            REQUIRE(kvspaceFree(store, key, NULL) == KVSPACE_OK);
        }
        REQUIRE(write(STDOUT_FILENO, "R", 1) == 1);
        for (;;)
            pause();
    }
    REQUIRE(kvspaceDeviceAllocate(0, &mapping) == KVSPACE_INVALID);
    uint64_t offset;
    REQUIRE(kvspaceRealloc(store, "/destination/keep", NULL, 8, 0, &offset) == KVSPACE_OK);
    REQUIRE(kvspaceDeviceOpen(store, "/destination/keep", &mapping) == KVSPACE_STORAGE_MISMATCH);
    void *publisher = kvspaceConnect(location);
    REQUIRE(publisher);
    REQUIRE(kvspaceDeviceAllocate(length, &mapping) == KVSPACE_OK);
    REQUIRE(read_value(mapping) == 0);
    REQUIRE(kvspaceDevicePublish(publisher, key, mapping, attributes, 2) == KVSPACE_INVALID);
    REQUIRE(kvspaceDeviceClose(mapping) == KVSPACE_OK);
    publish(publisher, 17);
    REQUIRE(kvspaceDeviceOpen(store, key, &mapping) == KVSPACE_OK);
    kvspaceClose(publisher);
    REQUIRE(kvspaceDeviceOpen(store, key, &other) == KVSPACE_MISSING);
    REQUIRE(read_value(mapping) == 17);
    REQUIRE(kvspaceDeviceClose(mapping) == KVSPACE_OK);
    puts("publisher close removed the key and preserved the imported mapping");
    publish(store, 41);
    REQUIRE(kvspaceResolveOffset(store, key, NULL, &offset) == KVSPACE_OK);
    const uint8_t *wire = kvspaceXvalueInProcessAddress(store) + offset;
    const kvspaceXvalueHead *head = (const void *)wire;
    REQUIRE(head->body_storage == KVSPACE_BODY_CUDA && head->bodylen == 96);
    REQUIRE(head->attrslen == sizeof attributes);
    REQUIRE(!memcmp(kvspaceXvalueHeadAttrs(wire), attributes, sizeof attributes));
    REQUIRE(kvspaceRealloc(store, key, NULL, 8, 0, &offset) == KVSPACE_STORAGE_MISMATCH);
    REQUIRE(kvspaceCp(store, key, "/copy") == KVSPACE_STORAGE_MISMATCH);
    REQUIRE(kvspaceCp(store, "/destination/keep", key) == KVSPACE_STORAGE_MISMATCH);
    REQUIRE(kvspaceCpdir(store, "/layers", "/destination") == KVSPACE_STORAGE_MISMATCH);
    REQUIRE(kvspaceCpdir(store, "/destination", "/layers") == KVSPACE_STORAGE_MISMATCH);
    REQUIRE(kvspaceResolveOffset(store, "/destination/keep", NULL, &offset) == KVSPACE_OK);
    REQUIRE(kvspaceDeviceOpen(store, key, &mapping) == KVSPACE_OK);
    pid_t reader = launch(arguments[0], location, "reader");
    REQUIRE(kvspaceDeviceOpen(store, key, &other) == KVSPACE_MISSING);
    REQUIRE(read_value(mapping) == 42);
    terminate(reader);
    REQUIRE(read_value(mapping) == 42);
    publish(store, 60);
    REQUIRE(kvspaceDeviceOpen(store, key, &other) == KVSPACE_OK);
    REQUIRE(kvspaceDeltree(store, "/layers") == KVSPACE_OK);
    REQUIRE(read_value(other) == 60 && read_value(mapping) == 42);
    REQUIRE(kvspaceDeviceClose(other) == KVSPACE_OK);
    REQUIRE(kvspaceDeviceClose(mapping) == KVSPACE_OK);
    puts("remote delete, reader death, key reuse and subtree deletion passed");
    pid_t producer = launch(arguments[0], location, "producer");
    REQUIRE(kvspaceDeviceOpen(store, key, &mapping) == KVSPACE_OK);
    terminate(producer);
    REQUIRE(read_value(mapping) == 71);
    write_value(mapping, 72);
    REQUIRE(read_value(mapping) == 72);
    REQUIRE(kvspaceDeviceOpen(store, key, &other) == KVSPACE_DEVICE_EXPIRED);
    REQUIRE(kvspaceFree(store, key, NULL) == KVSPACE_OK);
    REQUIRE(kvspaceDevicePublish(store, key, mapping, NULL, 0) == KVSPACE_OK);
    REQUIRE(kvspaceDeviceClose(mapping) == KVSPACE_OK);
    REQUIRE(kvspaceDeviceOpen(store, key, &other) == KVSPACE_OK);
    REQUIRE(read_value(other) == 72);
    REQUIRE(kvspaceFree(store, key, NULL) == KVSPACE_OK);
    REQUIRE(kvspaceDeviceClose(other) == KVSPACE_OK);
    puts("producer death, surviving mapping, expired handle and republication passed");
    publish(store, 18);
    REQUIRE(kvspaceDeviceOpen(store, key, &mapping) == KVSPACE_OK);
    REQUIRE(kvspaceDevicePublish(store, "/layers/second", mapping, NULL, 0) == KVSPACE_OK);
    REQUIRE(kvspaceFree(store, key, NULL) == KVSPACE_OK);
    REQUIRE(kvspaceDeviceOpen(store, "/layers/second", &other) == KVSPACE_OK);
    CUstream stream;
    REQUIRE(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING) == CUDA_SUCCESS);
    REQUIRE(cuMemsetD32Async((CUdeviceptr)mapping->address, 91, length / 4, stream) == CUDA_SUCCESS);
    REQUIRE(kvspaceDeviceClose(mapping) == KVSPACE_OK);
    REQUIRE(read_value(other) == 91);
    REQUIRE(cuStreamDestroy(stream) == CUDA_SUCCESS);
    REQUIRE(kvspaceFree(store, "/layers/second", NULL) == KVSPACE_OK);
    REQUIRE(kvspaceDeviceClose(other) == KVSPACE_OK);
    puts("independent publication and outstanding stream completion passed");
    size_t descriptors = descriptor_count();
    size_t before = available_memory();
    size_t allocated = 0;
    for (int iteration = 0; iteration < 64; ++iteration) {
        publish(store, iteration);
        if (!iteration)
            allocated = available_memory();
        REQUIRE(kvspaceDeviceOpen(store, key, &mapping) == KVSPACE_OK);
        REQUIRE(kvspaceFree(store, key, NULL) == KVSPACE_OK);
        REQUIRE(read_value(mapping) == iteration);
        REQUIRE(kvspaceDeviceClose(mapping) == KVSPACE_OK);
    }
    size_t after = available_memory();
    printf("64 cycles, available bytes before=%zu published=%zu after=%zu\n", before, allocated, after);
    printf("open descriptors before=%zu after=%zu\n", descriptors, descriptor_count());
    REQUIRE(descriptor_count() == descriptors);
    REQUIRE(after + length >= before);
    kvspaceClose(store);
    REQUIRE(cuDevicePrimaryCtxRelease(device) == CUDA_SUCCESS);
    const char *suffixes[] = {"", ".values.head", ".values.body"};
    for (size_t index = 0; index < sizeof suffixes / sizeof *suffixes; ++index) {
        char path[256];
        snprintf(path, sizeof path, "%s/storage%s", directory, suffixes[index]);
        REQUIRE(unlink(path) == 0);
    }
    REQUIRE(rmdir(directory) == 0);
    return 0;
}
