// Unit tests for the smoothing and FOV math. No GPU or runtime needed.
#include <cstdio>

#include "../src/common/stabilizer.h"

using namespace pox;

static int failures = 0;
#define CHECK(cond)                                                \
    do {                                                           \
        if (!(cond)) {                                             \
            printf("FAIL line %d: %s\n", __LINE__, #cond);         \
            ++failures;                                            \
        }                                                          \
    } while (0)

static float AngleDeg(const Quat& a, const Quat& b) {
    return 2.0f * std::acos(std::min(1.0f, std::fabs(Dot(Normalize(a), Normalize(b))))) * 180.0f / kPi;
}
static bool Near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }

int main() {
    const Quat identity{};
    const Quat yaw30 = FromAxisAngle(0, 1, 0, Radians(30));

    // Rotation matrix: +30 degrees of yaw turns forward (-Z) toward -X in a right-handed Y-up frame.
    const Mat3 m = ToMat3(yaw30);
    const float fx = -m.m[0][2], fz = -m.m[2][2];
    CHECK(Near(fx, -std::sin(Radians(30))));
    CHECK(Near(fz, -std::cos(Radians(30))));

    // Slerp endpoints and midpoint.
    CHECK(AngleDeg(Slerp(identity, yaw30, 0.0f), identity) < 0.1f);
    CHECK(AngleDeg(Slerp(identity, yaw30, 1.0f), yaw30) < 0.1f);
    CHECK(Near(AngleDeg(Slerp(identity, yaw30, 0.5f), identity), 15.0f, 0.1f));
    // Slerp takes the short way even when the target is the negated quaternion.
    CHECK(AngleDeg(Slerp(yaw30, Quat{-yaw30.x, -yaw30.y, -yaw30.z, -yaw30.w}, 0.5f), yaw30) < 0.1f);

    // RemoveRoll keeps yaw and pitch and leaves the camera's right vector level.
    const Quat tilted = Mul(Mul(FromAxisAngle(0, 1, 0, Radians(40)), FromAxisAngle(1, 0, 0, Radians(20))), FromAxisAngle(0, 0, 1, Radians(25)));
    const Mat3 level = ToMat3(RemoveRoll(tilted));
    CHECK(Near(level.m[1][0], 0.0f));  // right vector's height
    const Mat3 original = ToMat3(tilted);
    CHECK(Near(level.m[0][2], original.m[0][2]));  // same forward direction
    CHECK(Near(level.m[1][2], original.m[1][2]));
    CHECK(Near(level.m[2][2], original.m[2][2]));

    const Params wide = PresetParams(Preset::Wide);

    // The first frame snaps to the target.
    {
        Stabilizer s;
        CHECK(AngleDeg(s.Update(yaw30, -1.0, wide, false), yaw30) < 0.1f);
    }
    // Inside the dead zone it follows slowly.
    {
        Stabilizer s;
        s.Update(identity, -1.0, wide, false);
        const Quat small = FromAxisAngle(0, 1, 0, Radians(2));
        const Quat out = s.Update(small, 1.0 / 90.0, wide, false);
        CHECK(AngleDeg(out, identity) < 0.1f);
    }
    // Far outside the dead zone it moves much faster per frame than inside.
    {
        Stabilizer a, b;
        a.Update(identity, -1.0, wide, false);
        b.Update(identity, -1.0, wide, false);
        const float insideStep = AngleDeg(a.Update(FromAxisAngle(0, 1, 0, Radians(2)), 1.0 / 90.0, wide, false), identity) / 2.0f;
        const float outsideStep = AngleDeg(b.Update(FromAxisAngle(0, 1, 0, Radians(60)), 1.0 / 90.0, wide, false), identity) / 60.0f;
        CHECK(outsideStep > insideStep * 3.0f);
    }
    // The negated target is the same rotation, so it must not read as a big move.
    {
        Stabilizer a;
        a.Update(identity, -1.0, wide, false);
        const Quat out = a.Update(Quat{0, 0, 0, -1}, 1.0 / 90.0, wide, false);
        CHECK(AngleDeg(out, identity) < 0.01f);
    }
    // Smoothing strength doesn't depend on frame rate.
    {
        Stabilizer fast, slow;
        fast.Update(identity, -1.0, wide, false);
        slow.Update(identity, -1.0, wide, false);
        const Quat target = FromAxisAngle(0, 1, 0, Radians(3));
        Quat f{}, s{};
        for (int i = 0; i < 120; ++i) f = fast.Update(target, 1.0 / 120.0, wide, false);
        for (int i = 0; i < 60; ++i) s = slow.Update(target, 1.0 / 60.0, wide, false);
        CHECK(Near(AngleDeg(f, identity), AngleDeg(s, identity), 0.1f));
    }
    // A long pause snaps instead of swinging.
    {
        Stabilizer s;
        s.Update(identity, -1.0, wide, false);
        CHECK(AngleDeg(s.Update(yaw30, 5.0, wide, false), yaw30) < 0.1f);
    }
    // A sustained turn is eventually caught up with.
    {
        Stabilizer s;
        s.Update(identity, -1.0, wide, false);
        Quat out{};
        for (int i = 0; i < 2000; ++i) out = s.Update(yaw30, 1.0 / 90.0, wide, false);
        CHECK(AngleDeg(out, yaw30) < 0.5f);
    }
    // Keep Upright removes roll from the output.
    {
        Stabilizer s;
        const Quat out = s.Update(FromAxisAngle(0, 0, 1, Radians(30)), -1.0, wide, true);
        CHECK(AngleDeg(out, identity) < 0.1f);
    }

    // Output FOV matches the window shape, stays inside the source, and the crop shrinks it.
    {
        const TanFov src{-1.2f, 0.9f, 1.0f, -1.1f};
        for (float aspect : {1.0f, 16.0f / 9.0f, 0.75f}) {
            const TanFov o = ComputeOutputFov(src, 0.0f, false, aspect);
            CHECK(Near((o.right - o.left) / (o.up - o.down), aspect));
            CHECK(o.left >= src.left - 1e-3f && o.right <= src.right + 1e-3f);
            CHECK(o.up <= src.up + 1e-3f && o.down >= src.down - 1e-3f);
        }
        const TanFov sym = ComputeOutputFov(src, 0.0f, true, 1.0f);
        CHECK(Near(sym.left, -sym.right));
        CHECK(Near(sym.up, -sym.down));
        const TanFov cropped = ComputeOutputFov(src, 10.0f, true, 1.0f);
        CHECK(cropped.right < sym.right);
        CHECK(cropped.up < sym.up);
    }

    // Preset values match the ones read from OculusMirror.
    CHECK(PresetParams(Preset::Narrow).deadZoneDeg == 6.0f);
    CHECK(PresetParams(Preset::Narrow).cropDeg == 17.5f);
    CHECK(PresetParams(Preset::Mild).smoothOutside == 50.0f);
    CHECK(PresetParams(Preset::Strong).deadZoneDeg > PresetParams(Preset::Narrow).deadZoneDeg);
    CHECK(PresetParams(Preset::Strong).smoothInsidePct < PresetParams(Preset::Narrow).smoothInsidePct);
    CHECK(PresetParams(Preset::Strong).smoothOutside < PresetParams(Preset::Narrow).smoothOutside);

    printf(failures ? "test_stabilizer: %d FAILED\n" : "test_stabilizer: all passed\n", failures);
    return failures ? 1 : 0;
}
