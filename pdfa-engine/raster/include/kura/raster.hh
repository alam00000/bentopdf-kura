#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <string>
#include <tuple>
#include <vector>

namespace kura {
using Rasterizer = std::function<bool(int pageIndex, double dpi, int& width, int& height,
                                      std::string& rgb)>;

Rasterizer makeRasterizer(const void* data, std::size_t size, const std::string& password);
bool renderFirstPage(const std::string& pdf, double dpi, int& width, int& height, std::string& rgb);

using InkPlate = std::tuple<std::string, std::array<float, 4>, std::string>;
using PageDrawer = std::function<bool(int fullWidth, int fullHeight, const std::array<int, 4>& part, std::string& rgb,
                                      std::vector<InkPlate>& plates)>;
PageDrawer openPageDrawer(const std::string& pdf, const std::string& press, bool inks);
}
