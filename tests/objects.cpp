#include "objects.hpp"

#include <array>
#include <cstdlib>
#include <future>
#include <memory>
#include <thread>

#define CHECK(expr) do { if (!(expr)) std::abort(); } while (false)

int main()
{
    using tegra::ObjectKind;
    tegra::ObjectRegistry<int, ObjectKind::surface> surfaces;
    tegra::ObjectRegistry<int, ObjectKind::buffer> buffers;

    auto value = std::make_shared<int>(42);
    const auto id = surfaces.insert(value);
    const auto buffer = buffers.insert(std::make_shared<int>(7));
    CHECK(!surfaces.lookup(buffer) && !buffers.lookup(id));
    CHECK(!surfaces.lookup(0) && !surfaces.lookup(~0U));
    CHECK(!surfaces.remove(buffer));
    auto job_reference = surfaces.lookup(id);
    CHECK(job_reference && *job_reference == 42);
    const auto weak = std::weak_ptr(value);
    CHECK(surfaces.remove(id) == value);
    CHECK(!surfaces.lookup(id) && !surfaces.remove(id));
    value.reset();
    CHECK(!weak.expired() && *job_reference == 42);
    job_reference.reset();
    CHECK(weak.expired());
    CHECK(surfaces.insert(std::make_shared<int>(8)) != id);

    std::array<std::thread, 4> threads;
    for (auto &thread : threads) {
        thread = std::thread([&] {
            for (int index = 0; index < 250; ++index) {
                const auto local = surfaces.insert(std::make_shared<int>(index));
                const auto retained = surfaces.lookup(local);
                CHECK(retained && *retained == index);
                CHECK(surfaces.remove(local) == retained);
                CHECK(!surfaces.lookup(local));
            }
        });
    }
    for (auto &thread : threads)
        thread.join();

    bool implicit_retired = false;
    {
        tegra::ObjectRegistry<int, ObjectKind::image> images;
        images.insert(std::shared_ptr<int>(new int(1), [&](int *ptr) {
            delete ptr;
            CHECK(!images.lookup(0x50000001));
            implicit_retired = true;
        }));
    }
    CHECK(implicit_retired);

    const auto raced = surfaces.insert(std::make_shared<int>(11));
    std::promise<void> retained_signal;
    std::promise<void> closed_signal;
    std::thread reader([&] {
        const auto retained = surfaces.lookup(raced);
        CHECK(retained && *retained == 11);
        retained_signal.set_value();
        closed_signal.get_future().wait();
        CHECK(!surfaces.lookup(raced) && *retained == 11);
    });
    retained_signal.get_future().wait();
    std::thread destroyer([&] { surfaces.remove(raced); });
    destroyer.join();

    bool retired = false;
    auto final_object = std::shared_ptr<int>(new int(2), [&](int *ptr) {
        delete ptr;
        CHECK(!surfaces.lookup(id));
        retired = true;
    });
    surfaces.insert(std::move(final_object));
    surfaces.close();
    CHECK(retired);
    closed_signal.set_value();
    reader.join();
    surfaces.close();
    try {
        surfaces.insert(std::make_shared<int>(9));
        std::abort();
    } catch (const std::logic_error &) {
        CHECK(!surfaces.lookup(id));
    }
}
