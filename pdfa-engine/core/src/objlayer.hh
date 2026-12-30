#pragma once

#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageObjectHelper.hh>

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "ctx.hh"
#include "profile_events.hh"

namespace pdfa {
struct Widths {
  bool ok = false;
  int bytes = 1;
  std::vector<double> simple;
  std::map<int, double> cid;
  double dflt = 1000;
  double of(unsigned code) const {
    if (bytes == 1) return code < simple.size() ? simple[code] : 0;
    auto it = cid.find(static_cast<int>(code));
    return it == cid.end() ? dflt : it->second;
  }
};

Widths widthsOf(QPDFObjectHandle font);
struct ObjectChange {
  enum What { kLayer, kSet, kRemove, kFront, kBack } what = kLayer;
  QPDFObjectHandle layer;
  QPDFObjectHandle state;
  QPDFObjectHandle color;
  std::string tints;
  int render = -1;
  bool all = false;
  bool applyTransfer = false;
  std::function<bool(QPDFObjectHandle)> inLayer;
  std::function<bool(int page, const Box& box)> lies;
};
int changeObjectsByRules(Ctx& ctx, std::vector<QPDFPageObjectHelper>& pages, const std::vector<std::string>& ruleIds,
                         const ObjectChange& change, int& unmovable);
int layerObjectsByRules(Ctx& ctx, std::vector<QPDFPageObjectHelper>& pages, const std::vector<std::string>& ruleIds,
                        QPDFObjectHandle ocg, int& unmovable);
bool objectBoxesByRules(Ctx& ctx, const std::vector<std::string>& ruleIds, std::map<int, std::vector<Box>>& out);
}
