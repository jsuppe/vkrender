#pragma once

#include <cstdint>

// Shared-surface descriptors used by the renderer's image import
// (ExternalVideoPool) on every platform. These began as the wire messages of
// the vkdecoder pipe protocol; that protocol was retired for 1.0 and only the
// descriptor types remain. Handles are opaque uint64 values whose meaning is
// platform-defined (Windows: NT HANDLE valid in this process; Linux: dma-buf
// fds, with layout[]/drmModifier describing the planes).

namespace vkr::proto {

constexpr uint32_t kMaxPoolSize = 8;   // Windows: fixed pool, handles in PoolDesc
constexpr uint32_t kMaxSurfaces = 256; // dynamic surfaces (Android M12 composites
                                       // up to 12 streams x ~14-19 codec buffers)

#pragma pack(push, 4)

// NV12 sharing works on Linux (dma-buf carries explicit plane layouts) but is
// broken for Windows D3D11->Vulkan import on current NVIDIA drivers (the
// driver's plane-1 offset does not match the D3D11 NV12 allocation), so the
// Windows producers share single-plane BGRA8 (or RGB10A2) textures.
enum class SharedFormat : uint32_t {
    NV12 = 1,
    BGRA8 = 2,
    RGB10A2 = 3, // DXGI R10G10B10A2 == VK_FORMAT_A2B10G10R10_UNORM_PACK32; used for 10-bit (P010) sources
};

enum class Matrix : uint32_t { BT601 = 0, BT709 = 1 };
enum class Range  : uint32_t { Limited = 0, Full = 1 };

struct PlaneLayout {
    uint64_t offset;
    uint64_t pitch;
};

struct PoolDescMsg {
    uint32_t width;   // display width (even)
    uint32_t height;  // display height (even)
    SharedFormat format;
    Matrix   matrix;
    Range    range;
    uint32_t poolSize;
    uint32_t planeCount;                  // 2 for NV12
    uint32_t _pad;
    uint64_t textureHandle[kMaxPoolSize]; // valid in the renderer process
    PlaneLayout layout[2];                // unused on Windows (OPTIMAL tiling)
    uint64_t drmModifier;                 // unused on Windows
    uint64_t readyFenceHandle;            // timeline fence, producer signals
    uint64_t consumedFenceHandle;         // timeline fence, renderer signals
};

// Fence contract: before sampling a slot, wait readyFence >= its readyValue.
// The renderer signals consumedFence = V to promise it will never again read
// any frame whose readyValue is <= V; the producer may then reuse that slot.

// Linux: describes one shared surface (a dma-buf client buffer). Its fd(s)
// are passed alongside, in object order. Only numObjects == 1 (all planes in
// one buffer object) is currently supported by the renderer.
struct SurfaceDescMsg {
    uint32_t slotKey;       // stable surface identity
    uint32_t numPlanes;     // 2 for NV12
    uint32_t numObjects;    // == count of fds passed with it
    uint32_t _pad;
    uint64_t drmModifier;   // DRM format modifier of the buffer object(s)
    PlaneLayout plane[4];   // per plane; offset is within its buffer object
    uint32_t planeObject[4]; // which attached fd backs each plane
    uint64_t objectSize[4];
};

#pragma pack(pop)

} // namespace vkr::proto
