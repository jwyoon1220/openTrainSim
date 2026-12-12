/* PHX runtime ABI: in-process IPC (docs/engine-kernel.md 6.6). Not a security boundary.
 *
 * Ports: named endpoints with bounded queues; send copies the message (header + payload) in and
 * answers PHX_E_FULL when the queue is full, PHX_E_CLOSED when the port closed. FIFO per port.
 * receive copies it out; a payload larger than the caller's buffer stays queued
 * (PHX_E_BUFFER_TOO_SMALL, *payloadSize = what is needed).
 *
 * Requests: request() sends a message with a fresh correlation id; the receiver answers with
 * reply(correlationId, ...). An accepted request completes exactly once: the reply, a cancel, a
 * timeout in requestWait, or PHX_E_CLOSED when the port closes first. Later answers are refused
 * (PHX_E_CANCELLED). Release the PhxRequest when done with it.
 *
 * Events: publish copies the message to every port subscribed to the topic (order kept per
 * publisher). Channels: lock-free single-producer / single-consumer rings of fixed-size elements
 * (one producer thread, one consumer thread). Shared buffers: the newest snapshot of a fixed-size
 * block (one writer, one reader; intermediate snapshots may be skipped; zero copy). */
#ifndef PHX_ABI_IPC_H
#define PHX_ABI_IPC_H

#include "phx/abi/Kernel.h"

#define PHX_IPC_ABI_VERSION PHX_VERSION(1, 0)
#define PHX_MESSAGE_VERSION 1

typedef struct PhxMessageHeader {
    uint16_t version;      /* PHX_MESSAGE_VERSION */
    uint16_t flags;
    uint32_t size;         /* payload bytes */
    uint32_t type;         /* the protocol's message type */
    uint32_t sender;       /* the sender's id (module index, player id, ...) */
    uint64_t sequence;     /* per sender, increasing */
    uint64_t targetTick;   /* simulation input: the step it applies to (0: none) */
    uint64_t correlationId;/* set by the kernel for requests; 0 otherwise */
} PhxMessageHeader;

typedef struct PhxRequest PhxRequest;

struct PhxIpcApi {
    PhxAbiHeader header;
    /* ---- ports */
    PhxResult(PHX_CALL* createPort)(PhxStringView name, uint32_t capacity, HPort* out); /* empty name: anonymous */
    PhxResult(PHX_CALL* closePort)(HPort port);
    PhxResult(PHX_CALL* findPort)(PhxStringView name, HPort* out);
    PhxResult(PHX_CALL* send)(HPort to, const PhxMessageHeader* header, const void* payload);
    PhxResult(PHX_CALL* receive)(HPort port, uint64_t timeoutNs, PhxMessageHeader* header, void* buffer, uint64_t capacity, uint64_t* payloadSize);
    /* ---- requests */
    PhxResult(PHX_CALL* request)(HPort to, const PhxMessageHeader* header, const void* payload, PhxRequest** out);
    /* Waits; on timeout the request completes with PHX_E_TIMEOUT. *result: how it completed. */
    PhxResult(PHX_CALL* requestWait)(PhxRequest* r, uint64_t timeoutNs, PhxResult* result, void* reply, uint64_t capacity, uint64_t* replySize);
    uint32_t(PHX_CALL* requestCancel)(PhxRequest* r); /* 1: it was still pending (now PHX_E_CANCELLED) */
    void(PHX_CALL* requestRelease)(PhxRequest* r);
    PhxResult(PHX_CALL* reply)(uint64_t correlationId, PhxResult result, const void* data, uint64_t size);
    /* ---- events */
    PhxResult(PHX_CALL* subscribe)(PhxStringView topic, HPort port);
    PhxResult(PHX_CALL* unsubscribe)(PhxStringView topic, HPort port);
    PhxResult(PHX_CALL* publish)(PhxStringView topic, const PhxMessageHeader* header, const void* payload, uint32_t* delivered, uint32_t* full);
    /* ---- channels */
    PhxResult(PHX_CALL* createChannel)(uint32_t elementSize, uint32_t capacity, HChannel* out);
    PhxResult(PHX_CALL* destroyChannel)(HChannel channel);
    PhxResult(PHX_CALL* channelPush)(HChannel channel, const void* element); /* PHX_E_FULL */
    PhxResult(PHX_CALL* channelPop)(HChannel channel, void* element);        /* PHX_E_WOULD_BLOCK: empty */
    /* ---- shared buffers */
    PhxResult(PHX_CALL* createSharedBuffer)(uint32_t size, HSharedBuffer* out);
    PhxResult(PHX_CALL* destroySharedBuffer)(HSharedBuffer buffer);
    PhxResult(PHX_CALL* beginWrite)(HSharedBuffer buffer, void** block);
    PhxResult(PHX_CALL* publishBuffer)(HSharedBuffer buffer);
    PhxResult(PHX_CALL* acquireLatest)(HSharedBuffer buffer, const void** block, uint32_t* fresh);
};

#endif
