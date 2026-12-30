#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "profile_events.hh"
#include "profile_types.hh"

namespace pdfa {

long long sweepFormObjects(const std::vector<const PfCondition*>& conds, int logic, const Events& ev,
                           std::map<int, long long>& perPage, bool& supported,
                           std::vector<std::pair<int, Box>>* found = nullptr);
struct InkSheet {
  int page = -1, w = 0, h = 0;
  double dpi = 0, unit = 1;
  bool registrationApart = false;
  Box box;
  std::vector<InkPlate> plates;
};

const InkSheet* inkSheetOf(const Events& ev, const PageFacts& p, double dpi, bool registrationApart = false);
double inkPeakOf(const InkSheet& s, const std::vector<size_t>& plates, const Box& region, double side);
bool isProcessPlate(const std::string& name);
double rasterResolution(const PageFacts& p, double want);
void loadProfileShapes(const PfProfile& prof, Events& ev);

}
