#include "depth/depth_state.hh"

#include <cstdio>

using namespace VKIntox;

static int failures = 0;

static void expect(bool condition, const char* label)
{
    std::printf("    %-44s %s\n", label, condition ? "ok" : "FAIL");
    if (!condition)
        failures++;
}

static bool sameRect(const VkRect2D& a, const VkRect2D& b)
{
    return a.offset.x == b.offset.x && a.offset.y == b.offset.y
        && a.extent.width == b.extent.width && a.extent.height == b.extent.height;
}

int main()
{
    std::printf("\n1. viewport and scissor rects\n");
    {
        const VkViewport vp{10.5f, 20.5f, 100.0f, 50.0f, 0.0f, 1.0f};
        expect(sameRect(depthViewportArea(vp), {{10, 20}, {101, 51}}),
               "positive viewport rounds outward");

        const VkViewport flipped{10.0f, 70.0f, 100.0f, -50.0f, 0.0f, 1.0f};
        expect(sameRect(depthViewportArea(flipped), {{10, 20}, {100, 50}}),
               "negative-height viewport normalizes");
    }

    std::printf("\n2. intersection and clamping\n");
    {
        expect(sameRect(depthIntersectAreas({{0, 0}, {100, 100}}, {{25, 30}, {50, 40}}),
                        {{25, 30}, {50, 40}}),
               "intersection keeps overlap");
        expect(depthIntersectAreas({{0, 0}, {20, 20}}, {{30, 30}, {5, 5}}).extent.width == 0,
               "disjoint intersection is empty");

        expect(sameRect(depthClampArea({{-10, -20}, {100, 100}}, {64, 48, 1}),
                        {{0, 0}, {64, 48}}),
               "clamp handles negative offsets");
        expect(depthClampArea({{80, 0}, {20, 20}}, {64, 48, 1}).extent.width == 0,
               "off-image area is empty");
    }

    std::printf("\n3. coverage across draws\n");
    {
        const VkRect2D scene{{0, 0}, {1280, 720}};
        const VkRect2D smallDraw{{20, 10}, {120, 45}};
        expect(sameRect(depthUnionAreas(scene, smallDraw), scene),
               "small final draw keeps the scene area");
        expect(sameRect(depthUnionAreas({}, scene), scene),
               "first draw initializes the area");
        expect(sameRect(depthUnionAreas({{0, 0}, {640, 720}}, {{640, 0}, {640, 720}}), scene),
               "two tiles cover the full scene");
    }

    std::printf("\n4. stretch detection\n");
    {
        DepthState depth{};
        depth.extent = {1920, 1080, 1};
        expect(!depthAreaNeedsStretch(depth), "untracked area keeps fast path");

        depth.activeAreaValid = true;
        depth.activeArea = {{0, 0}, {1920, 1080}};
        expect(!depthAreaNeedsStretch(depth), "full tracked area keeps fast path");

        depth.activeArea = {{0, 0}, {1280, 720}};
        expect(depthAreaNeedsStretch(depth), "top-left smaller area stretches");

        depth.activeArea = {{100, 0}, {1920, 1080}};
        expect(depthAreaNeedsStretch(depth), "offset area stretches");
        expect(sameRect(depthEffectiveArea(depth), {{100, 0}, {1820, 1080}}),
               "effective area clamps to image");
    }

    std::printf("\n%s\n", failures == 0 ? "ALL PASS" : "FAILURES PRESENT");
    return failures == 0 ? 0 : 1;
}
