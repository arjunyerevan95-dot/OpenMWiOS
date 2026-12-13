#include "../../apps/openmw/ios/framewarp.hpp"
#include <cassert>
#include <iostream>
#include <limits>
#include <random>

using namespace OpenMWIOS::FrameWarp;
static constexpr Lens lens{ 1.325, 0.62, 2556, 1179 };

static Frame tick(unsigned n, Pose pose = {}, Mode mode = Mode::Look)
{
    return { pose.pending(0, 0), {}, lens, 1 + n / 60., n, 1, mode };
}

static bool near(double a, double b) { return std::abs(a - b) < 1e-6; }

static void exercise(Mode mode)
{
    History history;
    Counts counts;
    for (unsigned n = 0; n < 600; ++n)
    {
        Pose pose{ -0.005 * n, 0.03, -0.015 };
        Frame now = tick(n, pose, mode);
        Plan p = history.plan(now, true, true);
        assert(p.active && p.repeat == (n % 3 != 0));
        const Frame src = p.repeat ? history.source() : now;
        const unsigned drawSlot = p.repeat ? 1 - history.slot() : n % 2;
        assert(!p.repeat || drawSlot != history.slot());
        assert(src.tick == n - n % 3);
        Sample s = sample(src, now, now.axes, true);
        assert(!s.fallback && s.rays.covered(lens));
        assert(s.corrected == (mode == Mode::Look && p.repeat));
        if (!p.repeat || mode == Mode::Hold)
            assert(near(s.rays.centre.x, 0) && near(s.rays.centre.y, 0));
        counts.record(p, s);
        history.finish(now, p);
    }
    assert(counts.worlds == 200 && counts.repeats == 400 && counts.fallbacks == 0);
    std::cout << "PASS " << (mode == Mode::Hold ? "Hold" : "Look") << " 600 ticks / 200 fresh / 400 repeats / "
              << counts.corrections << " corrected, no read/clear alias\n";
}

int main()
{
    assert(requested.load() == Mode::Stock);
    exercise(Mode::Hold);
    exercise(Mode::Look);
    auto a = tick(1);
    const auto centre = project(a.axes, a.axes, lens);
    assert(near(centre.at(1, 1).x, lens.cropX()) && near(centre.at(1, 1).y, lens.cropY()));
    assert(near(centre.at(-1, -1).x, -lens.cropX()));
    const auto right = Pose{}.pending(.012, 0);
    const auto left = Pose{}.pending(-.012, 0);
    assert(sample(a, a, right, true).rays.centre.x > 0);
    assert(sample(a, a, left, true).rays.centre.x < 0);
    assert(sample(a, a, Pose{}.pending(0, .011), true).rays.centre.y < 0);
    assert(near(Pose{}.pending(0, 5).forward.z, -1));
    auto b = tick(2, { -.012, 0, 0 });
    assert(sample(a, b, b.axes, true).corrected);
    assert(!sample(b, b, b.axes, true).corrected);
    assert(!sample(a, b, Pose{ -.012, 0, 0 }.pending(-.012, 0), true).corrected);
    const auto frozen = sample(a, b, b.axes, true);
    for (int i = 0; i < 100; ++i)
        assert(near(sample(a, b, b.axes, true).rays.centre.x, frozen.rays.centre.x));
    assert(sample(a, b, b.axes, false).fallback);
    assert(sample(a, a, Pose{}.pending(0.4, 0), true).fallback);
    assert(!project(a.axes, Pose{}.pending(0.4, 0), lens).covered(lens));
    assert(project(Pose{ 3.14, 0, 0 }.pending(0, 0), Pose{ -3.14, 0, 0 }.pending(0, 0), lens).covered(lens));
    assert(Pose{}.pending(0, 0).valid());
    std::cout << "PASS centred crop, yaw, reversal, pitch limit, pending vs applied, frozen input, coverage, wrap\n";

    History h;
    assert(!h.plan(tick(1, {}, Mode::Stock), true, true).active);
    assert(!h.plan(a, false, true).active);
    assert(!h.plan(b, true, true).repeat); // planning alone never publishes
    h.finish(a, h.plan(a, true, true));
    assert(h.plan(b, true, true).repeat);
    assert(h.plan(b, true, false).reason == Reason::Missing);
    assert(h.plan(tick(4), true, true).reason == Reason::Gap);
    auto c = b;
    c.time += 0.08;
    assert(h.plan(c, true, true).reason == Reason::Gap);
    c = b;
    c.eye.x = 100;
    assert(h.plan(c, true, true).reason == Reason::Cut);
    c = b;
    c.lens.width += 100;
    assert(!h.plan(c, true, true).repeat);
    c = b;
    c.lens.y *= 1.02;
    assert(!h.plan(c, true, true).repeat);
    c = b;
    ++c.generation;
    assert(!h.plan(c, true, true).repeat);
    c = b;
    c.axes.up.y = std::numeric_limits<double>::quiet_NaN();
    assert(!h.plan(c, true, true).active);
    assert(h.plan(tick(2, { .12, 0, 0 }), true, true).reason == Reason::Coverage);
    h.finish(b, h.plan(b, false, true));
    assert(!h.plan(tick(3), true, true).repeat);
    std::cout << "PASS off, menu/return, invalid data, resize, FOV, cuts, generation, skipped/late ticks, GPU busy\n";

    std::mt19937 rng(87);
    std::uniform_real_distribution<double> angle(-1, 1);
    for (int i = 0; i < 10000; ++i)
    {
        Pose src{ 3 * angle(rng), 0.75 * angle(rng), angle(rng) };
        Pose dst{ src.yaw + .08 * angle(rng), src.pitch + .08 * angle(rng), src.roll + .04 * angle(rng) };
        const auto from = src.pending(0, 0), to = dst.pending(0, 0);
        assert(from.valid() && to.valid());
        const auto rays = project(from, to, lens);
        if (rays.covered(lens))
        {
            for (int j = 0; j < 16; ++j)
            {
                auto ray = rays.at(angle(rng), angle(rng));
                assert(ray.z > 0 && std::abs(ray.x / ray.z) < 1 && std::abs(ray.y / ray.z) < 1);
            }
        }
    }
    std::cout << "PASS 10000 random poses including roll and subpixel edge guards\n";
}
