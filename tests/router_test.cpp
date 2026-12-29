#include "../src/router.hpp"

#include <cassert>
#include <iostream>

int main() {
    assert(dar::singleAudibleDisplay({}) == -1);
    assert(dar::singleAudibleDisplay({0}) == 0);
    assert(dar::singleAudibleDisplay({1}) == 1);
    assert(dar::singleAudibleDisplay({0, 1}) == -1);

    std::vector<dar::AudibleWindow> windows;
    const std::string json =
        "{\"type\":\"edge-audible-windows\",\"windows\":["
        "{\"left\":-1920,\"top\":0,\"width\":1920,\"height\":1040,"
        "\"focused\":false,\"state\":\"maximized\"},"
        "{\"left\":100,\"top\":50,\"width\":800,\"height\":600,"
        "\"focused\":true,\"state\":\"normal\"}],\"sentAt\":123}";
    assert(dar::parseEdgeAudibleWindows(json, windows));
    assert(windows.size() == 2);
    assert(windows[0].bounds.left == -1920);
    assert(windows[0].bounds.right == 0);
    assert(!windows[0].focused);
    assert(windows[1].bounds.bottom == 650);
    assert(windows[1].focused);

    assert(dar::parseEdgeAudibleWindows(
        "{\"type\":\"edge-audible-windows\",\"windows\":[]}", windows));
    assert(windows.empty());
    assert(!dar::parseEdgeAudibleWindows("{\"type\":\"other\"}", windows));
    assert(!dar::parseEdgeAudibleWindows(
        "{\"type\":\"edge-audible-windows\",\"windows\":["
        "{\"left\":0,\"top\":0,\"width\":999999999,\"height\":10}]}",
        windows));
    assert(!dar::parseEdgeAudibleWindows(
        "{\"type\":\"edge-audible-windows\",\"windows\":["
        "{\"left\":0,\"top\":0,\"width\":10,\"height\":10,"
        "\"focused\":truex}]}",
        windows));
    assert(!dar::parseEdgeAudibleWindows(
        "{\"type\":\"edge-audible-windows\",\"windows\":["
        "{\"left\":0,\"top\":0,\"width\":10,\"height\":10}",
        windows));

    std::cout << "router tests passed\n";
    return 0;
}
