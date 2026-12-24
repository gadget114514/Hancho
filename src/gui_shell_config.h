#pragma once

#include "nlohmann/json.hpp"
#include <windows.h>
#include <climits>
#include <cstddef>
#include <cstdint>

namespace pc {

inline nlohmann::json SerializeWindowPlacement(const WINDOWPLACEMENT& wp) {
    return {
        {"flags", wp.flags},
        {"show_cmd", wp.showCmd},
        {"min_x", wp.ptMinPosition.x},
        {"min_y", wp.ptMinPosition.y},
        {"max_x", wp.ptMaxPosition.x},
        {"max_y", wp.ptMaxPosition.y},
        {"left", wp.rcNormalPosition.left},
        {"top", wp.rcNormalPosition.top},
        {"right", wp.rcNormalPosition.right},
        {"bottom", wp.rcNormalPosition.bottom}
    };
}

inline nlohmann::json SerializeColumnWidths(const int* widths, size_t count) {
    nlohmann::json arr = nlohmann::json::array();
    if (!widths) return arr;
    for (size_t i = 0; i < count; ++i) {
        arr.push_back(widths[i]);
    }
    return arr;
}

inline void ApplyShellLayoutToConfig(nlohmann::json& cfgJson,
                                     const WINDOWPLACEMENT* wp,
                                     const int* procWidths, size_t procCount,
                                     const int* taskWidths, size_t taskCount) {
    if (!cfgJson.is_object()) return;
    if (wp) {
        cfgJson["window_placement"] = SerializeWindowPlacement(*wp);
    }
    if (procWidths && procCount > 0) {
        cfgJson["process_list_column_widths"] = SerializeColumnWidths(procWidths, procCount);
    }
    if (taskWidths && taskCount > 0) {
        cfgJson["task_list_column_widths"] = SerializeColumnWidths(taskWidths, taskCount);
    }
}

inline void LoadShellLayoutFromConfig(const nlohmann::json& configJson,
                                      WINDOWPLACEMENT& outWp,
                                      bool& outHasWp,
                                      int* procWidths, size_t procCount,
                                      int* taskWidths, size_t taskCount,
                                      bool& outTaskWidthsCustomized) {
    if (!configJson.is_object()) return;

    auto placementIt = configJson.find("window_placement");
    if (placementIt != configJson.end() && placementIt->is_object()) {
        const auto readPlacementInt = [&](const char* key, int fallback) {
            auto it = placementIt->find(key);
            if (it == placementIt->end() || !it->is_number_integer()) return fallback;
            int64_t value = it->get<int64_t>();
            if (value < INT_MIN || value > INT_MAX) return fallback;
            return static_cast<int>(value);
        };
        outWp.length = sizeof(outWp);
        outWp.flags = static_cast<UINT>(readPlacementInt("flags", 0));
        outWp.showCmd = static_cast<UINT>(readPlacementInt("show_cmd", SW_SHOW));
        outWp.ptMinPosition.x = readPlacementInt("min_x", -1);
        outWp.ptMinPosition.y = readPlacementInt("min_y", -1);
        outWp.ptMaxPosition.x = readPlacementInt("max_x", -1);
        outWp.ptMaxPosition.y = readPlacementInt("max_y", -1);
        outWp.rcNormalPosition.left = readPlacementInt("left", 100);
        outWp.rcNormalPosition.top = readPlacementInt("top", 100);
        outWp.rcNormalPosition.right = readPlacementInt("right", 1560);
        outWp.rcNormalPosition.bottom = readPlacementInt("bottom", 1040);
        if (outWp.showCmd == SW_SHOWMINIMIZED || outWp.showCmd == SW_MINIMIZE) {
            outWp.showCmd = SW_SHOWNORMAL;
        }
        outHasWp = true;
    }

    const auto loadColumnWidths = [&configJson](const char* key, int* widths, size_t count) {
        if (!widths || count == 0) return;
        auto it = configJson.find(key);
        if (it == configJson.end() || !it->is_array()) return;
        for (size_t i = 0; i < count && i < it->size(); ++i) {
            const auto& value = (*it)[i];
            if (!value.is_number_integer()) continue;
            int64_t width = value.get<int64_t>();
            if (width > 0 && width <= INT_MAX) widths[i] = static_cast<int>(width);
        }
    };
    loadColumnWidths("process_list_column_widths", procWidths, procCount);
    if (configJson.contains("task_list_column_widths")) {
        loadColumnWidths("task_list_column_widths", taskWidths, taskCount);
        outTaskWidthsCustomized = true;
    }
}

} // namespace pc
