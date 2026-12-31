#include "kvspace_key.h"
#include "kvspace_recovery.h"
#include "kvspace_xvalue_internal.h"
#include <dlfcn.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>
#endif

#ifdef RECOVERY_TEST_HOOKS
#include "kvspace_test_hooks.h"
static _Thread_local unsigned resource_fault;
void kvspaceTestResourceFault(unsigned point) {
    resource_fault = point;
}
static void interrupt_resource_change(unsigned point) {
    if (resource_fault == point)
        _exit(point);
}
#else
#define interrupt_resource_change(point) ((void)0)
#endif

enum { RESOURCE_BUCKETS = 16384 };
typedef struct {
    uint32_t identities[RESOURCE_BUCKETS];
} resource_index_t;
typedef struct {
    uint64_t offset;
    uint64_t endpoint;
    uint32_t next_identity;
    uint32_t reclaimer_length, allocation_length;
    uint8_t bytes[];
} resource_record_t;

static bool valid_identifier(kvspace_bytes_t bytes) {
    return bytes.data && bytes.length && bytes.length <= INT32_MAX;
}
static bool valid_identity(const kvspace_resource_identity_t *identity) {
    return identity && valid_identifier(identity->reclaimer) && valid_identifier(identity->allocation);
}
static bool same_bytes(kvspace_bytes_t first, kvspace_bytes_t second) {
    return first.length == second.length && !memcmp(first.data, second.data, first.length);
}
typedef struct resource_extension {
    struct resource_extension *next;
    kvspace_t *store;
    kvspace_bytes_t reclaimer;
    kvspace_resource_release_t release;
    void *context, *library;
    uint64_t endpoint;
    int listener;
    pthread_t server;
    uint8_t bytes[];
} resource_extension_t;

static resource_extension_t **extension_link(kvspace_t *store, kvspace_bytes_t reclaimer) {
    resource_extension_t **link = &store->extensions;
    while (*link && !same_bytes((*link)->reclaimer, reclaimer))
        link = &(*link)->next;
    return link;
}
static kvspace_resource_identity_t identity_of(const resource_record_t *record) {
    return (kvspace_resource_identity_t){
        {record->bytes, record->reclaimer_length},
        {record->bytes + record->reclaimer_length, record->allocation_length}
    };
}
static uint32_t hash_identifier(uint32_t hash, kvspace_bytes_t bytes) {
    const uint8_t *data = bytes.data;
    hash ^= (uint32_t)bytes.length;
    for (uint64_t index = 0; index < bytes.length; ++index)
        hash = (hash ^ data[index]) * UINT32_C(16777619);
    return hash ^ (hash >> 16);
}
static resource_record_t *record_at(kvspace_t *store, uint32_t number) {
    return key_block_at(store, number);
}
uint64_t binding_offset(kvspace_t *store, uint64_t binding) {
    return managed_binding(binding) ? record_at(store, (uint32_t)binding)->offset : binding;
}
static uint32_t *identity_link(kvspace_t *store, const kvspace_resource_identity_t *identity) {
    resource_index_t *index = key_block_at(store, store->header->resource_index);
    uint32_t hash = hash_identifier(hash_identifier(0, identity->reclaimer), identity->allocation);
    uint32_t *link = &index->identities[hash % RESOURCE_BUCKETS];
    while (*link) {
        resource_record_t *record = record_at(store, *link);
        kvspace_resource_identity_t current = identity_of(record);
        if (same_bytes(current.allocation, identity->allocation) && same_bytes(current.reclaimer, identity->reclaimer))
            break;
        link = &record->next_identity;
    }
    return link;
}
static uint32_t find_identity(kvspace_t *store, const kvspace_resource_identity_t *identity) {
    return store->header->resource_index ? *identity_link(store, identity) : 0;
}
static uint32_t record_power(kvspace_resource_identity_t identity) {
    uint64_t size = sizeof(resource_record_t) + identity.reclaimer.length + identity.allocation.length;
    return 64 - __builtin_clzll(size - 1) - 2;
}
static uint32_t reserve_record(kvspace_t *store, kvspace_resource_identity_t identity) {
#ifdef RECOVERY_TEST_HOOKS
    if (resource_fault == KVSPACE_TEST_RESOURCE_FULL)
        return 0;
#endif
    if (!store->header->resource_index) {
        uint32_t empty = 0;
        uint32_t number = key_block_allocate(store, &empty, sizeof(resource_index_t));
        if (!number)
            return 0;
        memset(key_block_at(store, number), 0, sizeof(resource_index_t));
        __atomic_store_n(&store->header->resource_index, number, __ATOMIC_RELEASE);
    }
    uint32_t power = record_power(identity);
    uint32_t number = key_block_allocate(store, &store->header->free_tables[power], UINT64_C(4) << power);
    if (!number)
        return 0;
    resource_record_t *record = record_at(store, number);
    *record = (resource_record_t){.reclaimer_length = identity.reclaimer.length,
                                  .allocation_length = identity.allocation.length};
    pthread_mutex_lock(&store->local_state_lock);
    resource_extension_t *extension = *extension_link(store, identity.reclaimer);
    if (extension)
        record->endpoint = extension->endpoint;
    pthread_mutex_unlock(&store->local_state_lock);
    memcpy(record->bytes, identity.reclaimer.data, identity.reclaimer.length);
    memcpy(record->bytes + identity.reclaimer.length, identity.allocation.data, identity.allocation.length);
    return number;
}
static void discard_record(kvspace_t *store, uint32_t number) {
    uint32_t power = record_power(identity_of(record_at(store, number)));
    uint32_t *head = &store->header->free_tables[power];
    if (*head != number)
        key_block_release(store, head, number);
}

static int release_resource(kvspace_t *store, uint32_t number);
enum { RESOURCE_PREPARED = 1, RESOURCE_RELEASING, RESOURCE_COMMITTED };
enum { CHANGE_BINDING, CHANGE_ATTRIBUTES };

static void remove_record(kvspace_t *store, uint32_t number) {
    resource_record_t *record = record_at(store, number);
    kvspace_resource_identity_t identity = identity_of(record);
    uint32_t *link = identity_link(store, &identity);
    if (*link)
        *link = record->next_identity;
    discard_record(store, number);
}
static void publish_binding(kvspace_t *store, resource_change_t *change) {
    if (managed_binding(change->replacement)) {
        uint32_t number = (uint32_t)change->replacement;
        kvspace_resource_identity_t identity = identity_of(record_at(store, number));
        *identity_link(store, &identity) = number;
    } else if (change->replacement_offset == change->previous_offset) {
        uint8_t *wire = store->region_data.base + change->replacement_offset;
        storage_write_head(wire, change->body_length, change->attribute_length);
        memset(wire + KVSPACE_XVALUE_HEAD_LEN, 0, change->body_length + change->attribute_length);
    }
    apply_binding(store, node_at(store, change->node), change->directory, change->replacement,
                  change->generation, &change->parent_update);
    interrupt_resource_change(KVSPACE_TEST_RESOURCE_PUBLISHED);
    if (managed_binding(change->previous))
        remove_record(store, (uint32_t)change->previous);
}
static void complete_resource_change(kvspace_t *store, bool recovering) {
    resource_change_t *change = &store->header->resource_change;
    bool committed = __atomic_load_n(&change->phase, __ATOMIC_ACQUIRE) == RESOURCE_COMMITTED;
    if (committed) {
        switch (change->operation) {
        case CHANGE_BINDING:
            publish_binding(store, change);
            break;
        case CHANGE_ATTRIBUTES:
            record_at(store, (uint32_t)change->previous)->offset = change->replacement_offset;
            break;
        }
    } else if (change->operation == CHANGE_BINDING && managed_binding(change->replacement)) {
        discard_record(store, (uint32_t)change->replacement);
    }
    interrupt_resource_change(KVSPACE_TEST_RESOURCE_RECORDED);
    uint64_t discarded = committed ? change->previous_offset : change->replacement_offset;
    if (discarded != UNBOUND && change->previous_offset != change->replacement_offset &&
        (!recovering || nestedslotboxmalloc_allocated_size(store->region_header.base, discarded)))
        release_value_allocation(store, discarded);
    interrupt_resource_change(KVSPACE_TEST_RESOURCE_RELEASED);
    __atomic_store_n(&change->phase, 0, __ATOMIC_RELEASE);
}
int recover_resource_change(kvspace_t *store) {
    resource_change_t *change = &store->header->resource_change;
    if (__atomic_load_n(&change->phase, __ATOMIC_ACQUIRE) == RESOURCE_RELEASING) {
        int status = release_resource(store, (uint32_t)change->previous);
        if (status && __atomic_load_n(&change->phase, __ATOMIC_ACQUIRE) == RESOURCE_RELEASING)
            return status;
        if (!status)
            __atomic_store_n(&change->phase, RESOURCE_COMMITTED, __ATOMIC_RELEASE);
    }
    complete_resource_change(store, true);
    if (change->node)
        prune(store, node_at(store, change->node));
    return KVSPACE_OK;
}
static int commit_change(kvspace_t *store, resource_change_t change) {
    resource_change_t *journal = &store->header->resource_change;
    *journal = change;
    __atomic_store_n(&journal->phase, RESOURCE_PREPARED, __ATOMIC_RELEASE);
    interrupt_resource_change(KVSPACE_TEST_RESOURCE_PREPARED);
    if (change.operation == CHANGE_BINDING && managed_binding(change.previous)) {
        __atomic_exchange_n(&journal->phase, RESOURCE_RELEASING, __ATOMIC_ACQ_REL);
        int status = release_resource(store, (uint32_t)change.previous);
        if (status) {
            __atomic_store_n(&journal->phase, RESOURCE_PREPARED, __ATOMIC_RELEASE);
            complete_resource_change(store, false);
            return status;
        }
        interrupt_resource_change(KVSPACE_TEST_RESOURCE_PHYSICAL_RELEASE);
    }
    __atomic_exchange_n(&journal->phase, RESOURCE_COMMITTED, __ATOMIC_ACQ_REL);
    interrupt_resource_change(KVSPACE_TEST_RESOURCE_COMMITTED);
    complete_resource_change(store, false);
    return KVSPACE_OK;
}
int commit_resource_binding(kvspace_t *store, key_node_t *node, unsigned directory, uint64_t value,
                             uint32_t body_length, uint16_t attribute_length) {
    uint64_t previous = node->binding[directory];
    return commit_change(store, (resource_change_t){
        .operation = CHANGE_BINDING, .node = location(store, node), .directory = directory,
        .previous = previous, .replacement = value, .previous_offset = binding_offset(store, previous),
        .replacement_offset = binding_offset(store, value), .generation = binding_generation(store, previous, value),
        .parent_update = UINT64_MAX, .body_length = body_length, .attribute_length = attribute_length
    });
}

static bool valid_payload(kvspace_bytes_t descriptor, kvspace_bytes_t attributes) {
    return descriptor.data && descriptor.length && (!attributes.length || attributes.data) &&
           attributes.length <= UINT16_MAX && descriptor.length <= INT32_MAX - KVSPACE_XVALUE_HEAD_LEN - attributes.length;
}
static int allocate_resource_value(kvspace_t *store, uint8_t storage, kvspace_bytes_t descriptor,
                                   kvspace_bytes_t attributes, uint64_t *offset) {
    uint64_t length = KVSPACE_XVALUE_HEAD_LEN + descriptor.length + attributes.length;
    *offset = nestedslotboxmalloc_allocate(store->region_header.base, length);
    if (*offset == UNBOUND)
        return KVSPACE_BACKEND;
    uint8_t *wire = store->region_data.base + *offset;
    kvspaceXvalueHead head = {.bodylen = descriptor.length, .attrslen = attributes.length, .storage = storage};
    memcpy(wire, &head, sizeof head);
    memcpy(wire + sizeof head, descriptor.data, descriptor.length);
    if (attributes.length)
        memcpy(wire + sizeof head + descriptor.length, attributes.data, attributes.length);
    uint64_t effective;
    if (kvspaceXvalueHeadEffectiveLen(wire, length, &effective)) {
        release_value_allocation(store, *offset);
        return KVSPACE_INVALID;
    }
    return KVSPACE_OK;
}
static bool matches_binding(kvspace_t *store, uint64_t binding, bool directory,
                            const kvspace_resource_identity_t *expected) {
    if (expected)
        return managed_binding(binding) && (uint32_t)binding == find_identity(store, expected);
    if (binding == UNBOUND)
        return true;
    if (!directory || managed_binding(binding))
        return false;
    const kvspaceXvalueHead *head = (const void *)(store->region_data.base + binding);
    return !head->bodylen && !head->attrslen && head->storage == KVSPACE_STORAGE_INLINE;
}
static int bind_resource(kvspace_t *store, key_node_t *node, bool directory,
                         const kvspace_resource_t *resource, const kvspace_resource_identity_t *expected) {
    if (!matches_binding(store, node->binding[directory], directory, expected) ||
        find_identity(store, &resource->identity))
        return KVSPACE_CONFLICT;
    uint32_t number = reserve_record(store, resource->identity);
    if (!number)
        return KVSPACE_BACKEND;
    resource_record_t *record = record_at(store, number);
    int status = allocate_resource_value(store, resource->storage, resource->descriptor, resource->attributes,
                                         &record->offset);
    if (status) {
        discard_record(store, number);
        return status;
    }
    return commit_resource_binding(store, node, directory, RESOURCE_BINDING | number, 0, 0);
}
KVSPACE_PUBLIC int kvspaceBindResource(void *handle, const void *key, uint64_t length, const kvspace_anchor_t *anchor,
                                       kvspace_key_format_t format, const kvspace_resource_t *resource,
                                       const kvspace_resource_identity_t *expected) {
    if (!handle || !resource || !valid_identity(&resource->identity) || (expected && !valid_identity(expected)) ||
        !valid_payload(resource->descriptor, resource->attributes) ||
        resource->storage == KVSPACE_STORAGE_INLINE || resource->storage > KVSPACE_STORAGE_NETWORK)
        return KVSPACE_INVALID;
    path_input_t input;
    int status = open_path(&input, key, length, anchor, format);
    if (!status && !(status = index_enter(handle, true))) {
        key_node_t *node;
        status = locate(handle, &input.path, !expected, &node);
        if (!status) {
            status = bind_resource(handle, node, directory_path(&input.path), resource, expected);
            if (status)
                prune(handle, node);
        }
        index_leave(handle, true);
    }
    close_path(&input);
    return status;
}
static int read_resource(kvspace_t *store, uint64_t binding, kvspace_resource_t *resource,
                         uint8_t *buffer, uint64_t capacity, uint64_t *length) {
    if (!managed_binding(binding))
        return KVSPACE_MISSING;
    const resource_record_t *record = record_at(store, (uint32_t)binding);
    const kvspaceXvalueHead *head = (const void *)(store->region_data.base + record->offset);
    const uint8_t *descriptor = (const uint8_t *)(head + 1);
    uint64_t identifiers = (uint64_t)record->reclaimer_length + record->allocation_length;
    *length = identifiers + head->bodylen + head->attrslen;
    if (!buffer) {
        *resource = (kvspace_resource_t){
            .identity = {{NULL, record->reclaimer_length}, {NULL, record->allocation_length}},
            .descriptor = {NULL, head->bodylen}, .attributes = {NULL, head->attrslen}, .storage = head->storage
        };
        return KVSPACE_OK;
    }
    if (capacity < *length)
        return KVSPACE_CAPACITY;
    memcpy(buffer, record->bytes, identifiers);
    memcpy(buffer + identifiers, descriptor, head->bodylen + head->attrslen);
    *resource = (kvspace_resource_t){
        .identity = {{buffer, record->reclaimer_length}, {buffer + record->reclaimer_length, record->allocation_length}},
        .descriptor = {buffer + identifiers, head->bodylen},
        .attributes = {buffer + identifiers + head->bodylen, head->attrslen},
        .storage = head->storage
    };
    return KVSPACE_OK;
}
KVSPACE_PUBLIC int kvspaceReadResource(void *handle, const void *key, uint64_t length, const kvspace_anchor_t *anchor,
                                       kvspace_key_format_t format, kvspace_resource_t *resource,
                                       void *buffer, uint64_t capacity, uint64_t *out_length) {
    if (!handle || !resource || !out_length || (!buffer && capacity))
        return KVSPACE_INVALID;
    *out_length = 0;
    path_input_t input;
    int status = open_path(&input, key, length, anchor, format);
    if (!status && !(status = index_enter(handle, false))) {
        key_node_t *node;
        status = locate(handle, &input.path, false, &node);
        if (!status)
            status = read_resource(handle, node->binding[directory_path(&input.path)], resource,
                                   buffer, capacity, out_length);
        index_leave(handle, false);
    }
    close_path(&input);
    return status;
}
KVSPACE_PUBLIC int kvspaceSetResourceAttributes(void *handle, const kvspace_resource_identity_t *identity,
                                                kvspace_bytes_t attributes) {
    if (!handle || !valid_identity(identity))
        return KVSPACE_INVALID;
    kvspace_t *store = handle;
    int status = index_enter(store, true);
    if (status)
        return status;
    uint32_t number = find_identity(store, identity);
    uint64_t previous = number ? record_at(store, number)->offset : UNBOUND;
    if (previous == UNBOUND) {
        status = KVSPACE_MISSING;
    } else {
        const kvspaceXvalueHead *head = (const void *)(store->region_data.base + previous);
        kvspace_bytes_t descriptor = {head + 1, head->bodylen};
        uint64_t replacement;
        status = valid_payload(descriptor, attributes)
            ? allocate_resource_value(store, head->storage, descriptor, attributes, &replacement) : KVSPACE_INVALID;
        if (!status)
            status = commit_change(store, (resource_change_t){.operation = CHANGE_ATTRIBUTES, .previous = number,
                          .previous_offset = previous, .replacement_offset = replacement});
    }
    index_leave(store, true);
    return status;
}
KVSPACE_PUBLIC int kvspaceResourceState(void *handle, const kvspace_resource_identity_t *identity,
                                        kvspace_resource_state_t *state) {
    if (!handle || !valid_identity(identity) || !state)
        return KVSPACE_INVALID;
    int status = index_enter(handle, false);
    if (status)
        return status;
    uint32_t number = find_identity(handle, identity);
    *state = number ? KVSPACE_RESOURCE_BOUND : KVSPACE_RESOURCE_ABSENT;
    index_leave(handle, false);
    return KVSPACE_OK;
}
#ifdef RECOVERY_TEST_HOOKS
uint64_t kvspaceTestResourceOffset(void *handle, const kvspace_resource_identity_t *identity) {
    if (index_enter(handle, false))
        return UNBOUND;
    uint32_t number = find_identity(handle, identity);
    uint64_t offset = number ? record_at(handle, number)->offset : UNBOUND;
    index_leave(handle, false);
    return offset;
}
#endif

#ifdef __linux__
static int resource_socket(uint64_t endpoint, bool listen_for_requests) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    memcpy(address.sun_path + 1, &endpoint, sizeof endpoint);
    int descriptor = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (descriptor < 0)
        return -errno;
    const struct sockaddr *name = (const struct sockaddr *)&address;
    int result = listen_for_requests ? bind(descriptor, name, sizeof address) : connect(descriptor, name, sizeof address);
    if (!result && listen_for_requests)
        result = listen(descriptor, 1);
    if (!result)
        return descriptor;
    int status = -errno;
    close(descriptor);
    return status;
}
static bool same_user(int connection) {
    struct ucred credentials;
    socklen_t length = sizeof credentials;
    return !getsockopt(connection, SOL_SOCKET, SO_PEERCRED, &credentials, &length) && credentials.uid == geteuid();
}
static int serve_release(resource_extension_t *extension, int connection) {
    uint32_t number;
    if (recv(connection, &number, sizeof number, MSG_TRUNC) != sizeof number)
        return KVSPACE_INVALID;
    kvspace_t *store = extension->store;
    resource_change_t *change = &store->header->resource_change;
    uint32_t phase = __atomic_load_n(&change->phase, __ATOMIC_ACQUIRE);
    if (phase != RESOURCE_RELEASING)
        return phase == RESOURCE_COMMITTED ? KVSPACE_OK : KVSPACE_CONFLICT;
    if (change->previous != (RESOURCE_BINDING | number))
        return KVSPACE_CONFLICT;
    resource_record_t *record = record_at(store, number);
    if (record->endpoint != extension->endpoint)
        return KVSPACE_CONFLICT;
    kvspace_resource_identity_t identity = identity_of(record);
    int status = extension->release(extension->context, &identity);
    __atomic_store_n(&change->phase, status ? RESOURCE_PREPARED : RESOURCE_COMMITTED, __ATOMIC_RELEASE);
    return status;
}
static void *serve_releases(void *argument) {
    resource_extension_t *extension = argument;
    for (;;) {
        int connection = accept4(extension->listener, NULL, NULL, SOCK_CLOEXEC);
        if (connection < 0) {
            if (errno == EINTR)
                continue;
            return NULL;
        }
        int status = same_user(connection) ? serve_release(extension, connection) : -EACCES;
        send(connection, &status, sizeof status, MSG_NOSIGNAL);
        close(connection);
    }
}
static int release_remote(kvspace_t *store, uint64_t endpoint, uint32_t number) {
    int connection = resource_socket(endpoint, false);
    if (connection < 0)
        return connection;
    int status = KVSPACE_BACKEND;
    if (same_user(connection) && send(connection, &number, sizeof number, MSG_NOSIGNAL) == sizeof number) {
        ssize_t received;
        do {
            received = recv(connection, &status, sizeof status, MSG_TRUNC);
        } while (received < 0 && errno == EINTR);
        uint32_t phase = __atomic_load_n(&store->header->resource_change.phase, __ATOMIC_ACQUIRE);
        if (phase == RESOURCE_COMMITTED)
            status = KVSPACE_OK;
        else if (received != sizeof status || !status)
            status = KVSPACE_BACKEND;
    }
    close(connection);
    return status;
}
#endif
static int release_resource(kvspace_t *store, uint32_t number) {
    resource_record_t *record = record_at(store, number);
#ifdef __linux__
    if (record->endpoint)
        return release_remote(store, record->endpoint, number);
#endif
    kvspace_resource_identity_t identity = identity_of(record);
    pthread_mutex_lock(&store->local_state_lock);
    resource_extension_t *extension = *extension_link(store, identity.reclaimer);
    int status = extension ? extension->release(extension->context, &identity) : -ENOTCONN;
    pthread_mutex_unlock(&store->local_state_lock);
    return status;
}
static int start_release_server(resource_extension_t *extension) {
#ifdef __linux__
    if (getrandom(&extension->endpoint, sizeof extension->endpoint, 0) != sizeof extension->endpoint ||
        !extension->endpoint)
        return KVSPACE_BACKEND;
    extension->listener = resource_socket(extension->endpoint, true);
    if (extension->listener < 0)
        return extension->listener;
    if (pthread_create(&extension->server, NULL, serve_releases, extension)) {
        close(extension->listener);
        return KVSPACE_BACKEND;
    }
    return KVSPACE_OK;
#else
    (void)extension;
    return -ENOTSUP;
#endif
}
static int register_extension(kvspace_t *store, kvspace_bytes_t reclaimer, kvspace_resource_release_t release,
                              void *context, void *library, bool shared) {
    if (!store || store->process_id != (uint32_t)getpid() || !valid_identifier(reclaimer) || !release)
        return KVSPACE_INVALID;
    resource_extension_t *extension = malloc(sizeof *extension + reclaimer.length);
    if (!extension)
        return KVSPACE_BACKEND;
    *extension = (resource_extension_t){.store = store, .reclaimer = {extension->bytes, reclaimer.length},
                                        .release = release, .context = context, .library = library};
    memcpy(extension->bytes, reclaimer.data, reclaimer.length);
    pthread_mutex_lock(&store->local_state_lock);
    resource_extension_t **link = extension_link(store, reclaimer);
    int status = *link ? KVSPACE_CONFLICT : KVSPACE_OK;
    if (!status && shared)
        status = start_release_server(extension);
    if (!status)
        *link = extension;
    pthread_mutex_unlock(&store->local_state_lock);
    if (status)
        free(extension);
    return status;
}
KVSPACE_PUBLIC int kvspaceRegisterResourceExtension(void *handle, kvspace_bytes_t reclaimer,
                                                    kvspace_resource_release_t release, void *context) {
    return register_extension(handle, reclaimer, release, context, NULL, false);
}
KVSPACE_PUBLIC int kvspaceServeResourceExtension(void *handle, kvspace_bytes_t reclaimer,
                                                 kvspace_resource_release_t release, void *context) {
    return register_extension(handle, reclaimer, release, context, NULL, true);
}
KVSPACE_PUBLIC int kvspaceLoadResourceExtension(void *handle, kvspace_bytes_t reclaimer, const char *library_path,
                                                void *context) {
    if (!library_path || !handle || !valid_identifier(reclaimer))
        return KVSPACE_INVALID;
    char *path = realpath(library_path, NULL);
    if (!path)
        return KVSPACE_MISSING;
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    free(path);
    if (!library)
        return KVSPACE_BACKEND;
    kvspace_resource_release_t release = (kvspace_resource_release_t)dlsym(library, KVSPACE_RESOURCE_EXTENSION_RELEASE_SYMBOL);
    int status = register_extension(handle, reclaimer, release, context, library, false);
    if (status)
        dlclose(library);
    return status;
}
KVSPACE_PUBLIC int kvspaceUnregisterResourceExtension(void *handle, kvspace_bytes_t reclaimer) {
    kvspace_t *store = handle;
    if (!store || store->process_id != (uint32_t)getpid() || !valid_identifier(reclaimer))
        return KVSPACE_INVALID;
    pthread_mutex_lock(&store->local_state_lock);
    resource_extension_t **link = extension_link(store, reclaimer);
    resource_extension_t *extension = *link;
    if (extension)
        *link = extension->next;
    pthread_mutex_unlock(&store->local_state_lock);
    if (!extension)
        return KVSPACE_MISSING;
#ifdef __linux__
    if (extension->endpoint) {
        shutdown(extension->listener, SHUT_RDWR);
        pthread_join(extension->server, NULL);
        close(extension->listener);
    }
#endif
    if (extension->library)
        dlclose(extension->library);
    free(extension);
    return KVSPACE_OK;
}
void close_resource_extensions(kvspace_t *store) {
    if (store->process_id != (uint32_t)getpid())
        return;
    while (store->extensions)
        if (kvspaceUnregisterResourceExtension(store, store->extensions->reclaimer))
            abort();
}
