#include "device_exchange.h"
#include <fcntl.h>
#include <stdlib.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct device_export {
    device_descriptor_t body;
    int descriptor;
    struct device_export *next;
    char key[];
} device_export_t;

struct device_exchange {
    struct sockaddr_un address;
    int listener;
    pthread_t worker;
    pthread_mutex_t lock;
    device_export_t *exports;
};

typedef struct {
    device_descriptor_t body;
    uint8_t remove;
} device_request_t;

static struct sockaddr_un endpoint_address(const device_descriptor_t *body) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    memcpy(address.sun_path + 1, body->endpoint, sizeof body->endpoint);
    return address;
}

static int transfer_descriptor(int connection, int *descriptor, bool sending) {
    uint8_t result = sending;
    struct iovec payload = {&result, sizeof result};
    union {
        struct cmsghdr alignment;
        unsigned char buffer[CMSG_SPACE(sizeof(int))];
    } control = {0};
    struct msghdr message = {.msg_iov = &payload, .msg_iovlen = 1,
                             .msg_control = control.buffer, .msg_controllen = sizeof control.buffer};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    if (sending) {
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(header), descriptor, sizeof(int));
        return sendmsg(connection, &message, MSG_NOSIGNAL) == 1 ? KVSPACE_OK : KVSPACE_BACKEND;
    }
    if (recvmsg(connection, &message, MSG_CMSG_CLOEXEC) != 1)
        return KVSPACE_BACKEND;
    if (!result)
        return KVSPACE_DEVICE_EXPIRED;
    header = CMSG_FIRSTHDR(&message);
    if (!header || header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS ||
        header->cmsg_len != CMSG_LEN(sizeof(int)))
        return KVSPACE_BACKEND;
    memcpy(descriptor, CMSG_DATA(header), sizeof(int));
    return KVSPACE_OK;
}

static void release_export(device_export_t *entry) {
    close(entry->descriptor);
    free(entry);
}

static bool same_user(int connection) {
    struct ucred peer;
    socklen_t length = sizeof peer;
    struct timeval timeout = {.tv_sec = 2};
    return getsockopt(connection, SOL_SOCKET, SO_PEERCRED, &peer, &length) == 0 &&
           peer.uid == geteuid() &&
           setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0;
}

static void serve_request(struct device_exchange *exchange, int connection) {
    device_request_t request;
    if (!same_user(connection) || recv(connection, &request, sizeof request, MSG_TRUNC) != sizeof request)
        return;
    pthread_mutex_lock(&exchange->lock);
    device_export_t **link = &exchange->exports;
    while (*link && memcmp(&(*link)->body, &request.body, sizeof request.body))
        link = &(*link)->next;
    device_export_t *entry = *link;
    if (entry && !request.remove) {
        transfer_descriptor(connection, &entry->descriptor, true);
    } else {
        if (entry) {
            *link = entry->next;
            release_export(entry);
        }
        send(connection, "", 1, MSG_NOSIGNAL);
    }
    pthread_mutex_unlock(&exchange->lock);
}

static void *serve_exports(void *argument) {
    struct device_exchange *exchange = argument;
    for (;;) {
        int connection = accept4(exchange->listener, NULL, NULL, SOCK_CLOEXEC);
        if (connection < 0) {
            if (errno == EINTR)
                continue;
            return NULL;
        }
        serve_request(exchange, connection);
        close(connection);
    }
}

static int start_exchange(kvspace_t *store, const device_descriptor_t *body) {
    struct device_exchange *exchange = calloc(1, sizeof *exchange);
    if (!exchange)
        return KVSPACE_BACKEND;
    exchange->address = endpoint_address(body);
    exchange->listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (exchange->listener < 0 ||
        bind(exchange->listener, (struct sockaddr *)&exchange->address, sizeof exchange->address) ||
        listen(exchange->listener, 64) || pthread_mutex_init(&exchange->lock, NULL))
        goto failed;
    if (pthread_create(&exchange->worker, NULL, serve_exports, exchange)) {
        pthread_mutex_destroy(&exchange->lock);
        goto failed;
    }
    store->device_exchange = exchange;
    return KVSPACE_OK;
failed:
    if (exchange->listener >= 0)
        close(exchange->listener);
    free(exchange);
    return KVSPACE_BACKEND;
}

int device_exchange_register(kvspace_t *store, const char *key, int descriptor, device_descriptor_t *body) {
    if (getrandom(body->allocation, sizeof body->allocation, 0) != sizeof body->allocation)
        return KVSPACE_BACKEND;
    if (!store->device_exchange &&
        (getrandom(body->endpoint, sizeof body->endpoint, 0) != sizeof body->endpoint ||
         start_exchange(store, body) != KVSPACE_OK))
        return KVSPACE_BACKEND;
    struct device_exchange *exchange = store->device_exchange;
    memcpy(body->endpoint, exchange->address.sun_path + 1, sizeof body->endpoint);
    device_export_t *entry = malloc(sizeof *entry + strlen(key) + 1);
    if (!entry)
        return KVSPACE_BACKEND;
    entry->descriptor = fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
    if (entry->descriptor < 0) {
        free(entry);
        return KVSPACE_BACKEND;
    }
    strcpy(entry->key, key);
    entry->body = *body;
    pthread_mutex_lock(&exchange->lock);
    entry->next = exchange->exports;
    exchange->exports = entry;
    pthread_mutex_unlock(&exchange->lock);
    return KVSPACE_OK;
}

static int request_export(const device_descriptor_t *body, int *descriptor) {
    struct sockaddr_un address = endpoint_address(body);
    int connection = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (connection < 0)
        return KVSPACE_BACKEND;
    device_request_t request = {.body = *body, .remove = descriptor == NULL};
    int status = KVSPACE_BACKEND;
    struct timeval timeout = {.tv_sec = 2};
    if (setsockopt(connection, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) ||
        connect(connection, (struct sockaddr *)&address, sizeof address)) {
        if (errno == ECONNREFUSED)
            status = KVSPACE_DEVICE_EXPIRED;
    } else if (same_user(connection) &&
               send(connection, &request, sizeof request, MSG_NOSIGNAL) == sizeof request) {
        uint8_t receipt;
        status = descriptor ? transfer_descriptor(connection, descriptor, false) :
                 recv(connection, &receipt, 1, 0) == 1 ? KVSPACE_OK : KVSPACE_BACKEND;
    }
    close(connection);
    return status;
}

int device_exchange_open(const device_descriptor_t *body, int *descriptor) {
    return request_export(body, descriptor);
}

int device_exchange_remove(const device_descriptor_t *body) {
    int status = request_export(body, NULL);
    return status == KVSPACE_DEVICE_EXPIRED ? KVSPACE_OK : status;
}

void device_exchange_close(kvspace_t *store) {
    struct device_exchange *exchange = store->device_exchange;
    if (!exchange)
        return;
    bool owner = store->process_id == (uint32_t)getpid();
    if (owner) {
        shutdown(exchange->listener, SHUT_RDWR);
        pthread_join(exchange->worker, NULL);
        pthread_mutex_destroy(&exchange->lock);
    }
    close(exchange->listener);
    while (exchange->exports) {
        device_export_t *entry = exchange->exports;
        exchange->exports = entry->next;
        if (owner)
            device_unpublish(store, entry->key, &entry->body);
        release_export(entry);
    }
    free(exchange);
}
