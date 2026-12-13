#pragma once

// OMW-FW-01. The planner is independent of UIKit, OSG, and the GL context.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#define OMW_IOS_FRAMEWARP 1
#endif
#endif

namespace OpenMWIOS::FrameWarp
{
    enum class Mode : unsigned { Stock, Hold, Look };
    inline std::atomic<Mode> requested{ Mode::Stock };
    inline std::atomic<bool> touchActive{ false };
    inline std::atomic<unsigned> epoch{ 0 };

    inline double seconds()
    {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    struct Vec
    {
        double x = 0, y = 0, z = 0;
        Vec operator+(Vec b) const { return { x + b.x, y + b.y, z + b.z }; }
        Vec operator-(Vec b) const { return { x - b.x, y - b.y, z - b.z }; }
        Vec operator*(double k) const { return { x * k, y * k, z * k }; }
        double dot(Vec b) const { return x * b.x + y * b.y + z * b.z; }
        bool finite() const { return std::isfinite(x) && std::isfinite(y) && std::isfinite(z); }
    };

    // The columns of an OSG row-vector view matrix are right, up, and BACK.
    struct Basis
    {
        Vec right, up, forward;
        bool valid() const
        {
            return std::abs(right.dot(right) - 1) < 1e-4 && std::abs(up.dot(up) - 1) < 1e-4
                && std::abs(forward.dot(forward) - 1) < 1e-4 && std::abs(right.dot(up)) < 1e-4
                && std::abs(right.dot(forward)) < 1e-4 && std::abs(up.dot(forward)) < 1e-4;
        }
        bool different(const Basis& b) const
        {
            const Vec r = right - b.right, f = forward - b.forward;
            return r.dot(r) + f.dot(f) > 1e-12;
        }
    };

    struct Pose
    {
        double yaw = 0, pitch = 0, roll = 0, extraPitch = 0;
        // Only motion still in SDL is pending. Motion already applied is in the view.
        Basis pending(double dx, double dy) const
        {
            constexpr double limit = 1.5707963267948966 - 1e-6;
            const double y = yaw - dx, p = std::clamp(pitch - dy, -limit, limit) + extraPitch;
            const double c = std::cos(y), s = std::sin(y), h = std::cos(p), v = std::sin(p);
            const Vec r{ c, s, 0 }, f{ -s * h, c * h, v }, u{ s * v, -c * v, h };
            const double a = std::cos(roll), b = std::sin(roll);
            return { r * a - u * b, u * a + r * b, f };
        }
    };

    // Native centre pixels plus at least 4 percent real scene on each side.
    inline int padded(int n) { return n + 2 * ((n + 24) / 25); }

    struct Lens
    {
        double x = 0, y = 0; // visible half tangents
        int width = 0, height = 0;
        double cropX() const { return double(width) / padded(width); }
        double cropY() const { return double(height) / padded(height); }
        bool valid() const
        {
            return width >= 16 && height >= 16 && width <= 8192 && height <= 8192 && x > 0 && y > 0
                && std::isfinite(x) && std::isfinite(y);
        }
        bool same(const Lens& b) const
        {
            return width == b.width && height == b.height && x == b.x && y == b.y;
        }
    };

    struct Rays
    {
        Vec horizontal, vertical, centre;
        Vec at(double x, double y) const { return centre + horizontal * x + vertical * y; }
        bool covered(const Lens& lens) const
        {
            // With positive denominators, four corners bound the whole rectangle.
            const double mx = 1 - 2.0 / padded(lens.width), my = 1 - 2.0 / padded(lens.height);
            for (int i = 0; i < 4; ++i)
            {
                const Vec v = at(i & 1 ? 1 : -1, i & 2 ? 1 : -1);
                if (!v.finite() || v.z <= 0 || std::abs(v.x) > mx * v.z || std::abs(v.y) > my * v.z)
                    return false;
            }
            return true;
        }
    };

    inline Rays project(const Basis& source, const Basis& target, const Lens& lens)
    {
        // Destination rays in the source camera's axes. GL samples from the bottom left.
        const auto transform = [&](Vec v) -> Vec {
            return { v.dot(source.right) * lens.cropX() / lens.x,
                v.dot(source.up) * lens.cropY() / lens.y, v.dot(source.forward) };
        };
        return { transform(target.right * lens.x), transform(target.up * lens.y), transform(target.forward) };
    }

    struct Frame
    {
        Basis axes;
        Vec eye;
        Lens lens;
        double time = 0;
        unsigned tick = 0, generation = 0;
        Mode mode = Mode::Stock;
        bool valid() const
        {
            return mode != Mode::Stock && lens.valid() && axes.valid() && eye.finite()
                && std::isfinite(time) && time > 0;
        }
    };

    enum class Reason { Normal, Start, Ineligible, Gap, Cut, Coverage, Missing };
    struct Plan
    {
        bool active = false, repeat = false;
        Reason reason = Reason::Normal;
    };

    class History
    {
    public:
        void reset() { mValid = false; }
        const Frame& source() const { return mSource; }
        unsigned slot() const { return mSource.tick & 1u; }
        Plan plan(const Frame& now, bool eligible, bool ready) const
        {
            if (now.mode == Mode::Stock)
                return {};
            if (!eligible || !now.valid())
                return { false, false, Reason::Ineligible };
            if (!mValid || now.generation != mSource.generation || now.mode != mSource.mode)
                return { true, false, Reason::Start };
            if (!now.lens.same(mSource.lens) || now.tick != mLastTick + 1 || now.time <= mLastTime
                || now.time - mLastTime > 0.040 || now.time - mSource.time > 0.065)
                return { true, false, Reason::Gap };
            const Vec delta = now.eye - mSource.eye;
            if (delta.dot(delta) > 32 * 32 || now.axes.forward.dot(mSource.axes.forward) < 0.98
                || now.axes.up.dot(mSource.axes.up) < 0.98)
                return { true, false, Reason::Cut };
            // Schedule by elapsed time. Never burst to repay a dropped frame.
            if (now.time - mSource.time >= 0.049)
                return { true, false, Reason::Normal };
            if (!ready)
                return { true, false, Reason::Missing };
            if (now.mode == Mode::Look && !project(mSource.axes, now.axes, now.lens).covered(now.lens))
                return { true, false, Reason::Coverage };
            return { true, true, Reason::Normal };
        }

        // Commit only from the canvas draw, never at plan/cull time.
        void finish(const Frame& now, Plan plan)
        {
            mValid = plan.active && now.valid();
            if (mValid && !plan.repeat)
                mSource = now;
            mLastTick = now.tick;
            mLastTime = now.time;
        }
    private:
        Frame mSource{};
        bool mValid = false;
        unsigned mLastTick = 0;
        double mLastTime = 0;
    };

    struct Sample
    {
        Rays rays;
        bool corrected = false, fallback = false;
    };

    inline Sample sample(const Frame& source, const Frame& current, Basis latest, bool lateValid)
    {
        const auto centre = project(source.axes, source.axes, source.lens);
        if (current.mode != Mode::Look)
            return { centre, false, false };
        if (lateValid && latest.valid())
        {
            const auto rays = project(source.axes, latest, source.lens);
            if (rays.covered(source.lens))
                return { rays, source.axes.different(latest), false };
        }
        const auto applied = project(source.axes, current.axes, source.lens);
        if (applied.covered(source.lens))
            return { applied, source.axes.different(current.axes), true };
        return { centre, false, true };
    }

    struct Counts
    {
        unsigned ticks = 0, worlds = 0, repeats = 0, corrections = 0, fallbacks = 0, bypasses = 0;
        unsigned gaps = 0, cuts = 0, coverage = 0, missing = 0, late = 0;
        void record(Plan p, Sample s, bool worldCulled = true)
        {
            ++ticks;
            repeats += unsigned(p.repeat);
            worlds += unsigned(!p.repeat && worldCulled);
            gaps += unsigned(p.reason == Reason::Gap);
            cuts += unsigned(p.reason == Reason::Cut);
            coverage += unsigned(p.reason == Reason::Coverage);
            missing += unsigned(p.reason == Reason::Missing);
            late += unsigned(s.fallback);
            corrections += unsigned(s.corrected);
            fallbacks += unsigned(s.fallback || (p.reason != Reason::Normal && p.reason != Reason::Start));
            bypasses += unsigned(!p.active && p.reason == Reason::Ineligible);
        }
    };

    inline std::atomic<unsigned> worldHz{ 0 }, tickHz{ 0 }, correctedHz{ 0 }, bypassHz{ 0 };
}
