#pragma once

#include "objects.hpp"
#include "vic.hpp"

#include <va/va_backend.h>

#include <condition_variable>
#include <deque>
#include <thread>
#include <vector>

namespace tegra::va {

struct Surface {
    Nv12Layout layout;
    std::shared_ptr<GemBuffer> backing;
    unsigned pending = 0;
    bool cpu_busy = false;
    VAStatus failure = VA_STATUS_SUCCESS;
};

struct Config {};

struct Picture {
    bool active = false;
    std::shared_ptr<Surface> destination;
    std::shared_ptr<Surface> source;
};

struct Buffer {
    std::vector<std::byte> bytes;
    std::weak_ptr<Picture> owner;
    unsigned maps = 0;
    bool copying = false;
    unsigned element_size = 0;
    VABufferType type = VABufferTypeMax;
};

struct Image {
    VAImage layout{};
    std::shared_ptr<Buffer> buffer;
};

class Display {
public:
    explicit Display(int fd);
    ~Display();

    // Queue admission and VA object metadata are serialized by this mutex.
    // The worker releases it before issuing commands or waiting on hardware.
    std::mutex mutex;
    ObjectRegistry<Config, ObjectKind::config> configs;
    ObjectRegistry<Picture, ObjectKind::context> contexts;
    ObjectRegistry<Surface, ObjectKind::surface> surfaces;
    ObjectRegistry<Buffer, ObjectKind::buffer> buffers;
    ObjectRegistry<Image, ObjectKind::image> images;

    std::shared_ptr<DrmDevice> device;
    // These two fields are protected by the libva callback admission lock.
    unsigned calls = 0;
    bool closing = false;

    VAStatus enqueue(Picture &picture);
    void completed_cpu_access() { ready_.notify_all(); }
    VAStatus wait(Surface &surface, std::unique_lock<std::mutex> &lock, std::uint64_t timeout_ns);

private:
    struct Job {
        std::shared_ptr<Surface> source;
        std::shared_ptr<Surface> destination;
    };
    void process();

    Vic42 vic_;
    std::condition_variable ready_;
    std::deque<Job> jobs_;
    bool stopping_ = false;
    std::thread worker_;
};

}  // namespace tegra::va
