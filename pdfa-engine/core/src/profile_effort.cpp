#include <qpdf/QPDFPageObjectHelper.hh>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "check_registry.hh"
#include "profile_events.hh"
#include "profile_spatial.hh"

namespace pdfa {
namespace {

const std::map<std::string, std::string>& operatorGroups() {
  static const std::map<std::string, std::string> t = [] {
    const std::pair<const char*, std::vector<const char*>> rows[] = {
        {"general_state", {"w", "J", "j", "M", "d", "ri", "i", "gs"}},
        {"special_state", {"q", "Q", "cm"}},
        {"path", {"m", "l", "c", "v", "y", "h", "re"}},
        {"painting", {"S", "s", "f", "F", "f*", "B", "B*", "b", "b*", "n"}},
        {"clipping", {"W", "W*"}},
        {"text_object", {"BT", "ET"}},
        {"text_state", {"Tc", "Tw", "Tz", "TL", "Tf", "Tr", "Ts"}},
        {"text_position", {"Td", "TD", "Tm", "T*"}},
        {"text_showing", {"Tj", "TJ", "'", "\""}},
        {"type3", {"d0", "d1"}},
        {"colour", {"CS", "cs", "SC", "SCN", "sc", "scn", "G", "g", "RG", "rg", "K", "k"}},
        {"shading", {"sh"}},
        {"inline_image", {"BI", "ID", "EI"}},
        {"xobject", {"Do"}},
        {"marked_content", {"MP", "DP", "BMC", "BDC", "EMC"}},
        {"compatibility", {"BX", "EX"}}};
    std::map<std::string, std::string> m;
    for (const auto& r : rows) {
      for (const char* o : r.second) m[o] = r.first;
    }
    return m;
  }();
  return t;
}

struct Effort : QPDFObjectHandle::ParserCallbacks {
  struct Setting {
    std::string value, group;
    bool used = true;
    bool inherited = false;
  };
  using State = std::map<std::string, Setting>;
  struct Open {
    std::string op;
    long marks = 0;
    long changes = 0;
  };

  std::map<std::string, std::array<long, 2>> counts;
  State state;
  std::vector<State> saved;
  std::vector<Open> saves, marked, compat;
  std::vector<std::string> path, position;
  std::string operands;
  size_t operandCount = 0;
  bool emptyText = true, clips = false;
  long painted = 0, changed = 0, shownAtBT = 0, unknown = 0;
  std::vector<std::pair<long, size_t>> clipAt;

  void waste(const std::string& group, long n = 1) { counts[group][1] += n; }

  void set(const std::string& key, const std::string& value, const std::string& group) {
    Setting& s = state[key];
    if (s.value == value) {
      waste(group);
      return;
    }
    if (!s.used && !s.inherited) waste(s.group);
    s = {value, group, false, false};
    ++changed;
  }

  void use(std::initializer_list<const char*> keys) {
    for (const char* k : keys) {
      auto it = state.find(k);
      if (it != state.end()) it->second.used = true;
    }
  }

  void useAll() {
    for (auto& s : state) s.second.used = true;
  }

  void drop() {
    for (const auto& [k, s] : state) {
      if (!s.used && !s.inherited) waste(s.group);
    }
  }

  void restore() {
    if (saves.empty()) return;
    State before = saved.back();
    for (auto& [k, s] : before) {
      auto now = state.find(k);
      if (now != state.end() && now->second.inherited && now->second.used) s.used = true;
    }
    drop();
    if (saves.back().marks == painted || saves.back().changes == changed) waste("special_state", 2);
    while (!clipAt.empty() && clipAt.back().second >= saves.size()) {
      if (clipAt.back().first == painted) waste("clipping");
      clipAt.pop_back();
    }
    state = before;
    saved.pop_back();
    saves.pop_back();
  }

  void text(bool shows) {
    if (!shows) {
      waste("text_showing");
      return;
    }
    ++painted;
    position.clear();
    use({"Tc", "Tw", "Tz", "TL", "Tf", "Tr", "Ts", "fill", "gs", "ri", "i"});
    auto tr = state.find("Tr");
    std::string mode = tr == state.end() ? "0" : tr->second.value;
    if (mode != "0" && mode != "3" && mode != "4" && mode != "7") use({"stroke", "w", "J", "j", "M", "d"});
  }

  void endPath(const std::string& op) {
    bool paints = op != "n";
    if (clips) {
      ++changed;
      clipAt.push_back({painted, saves.size()});
    }
    if (paints) {
      bool both = op[0] == 'B' || op[0] == 'b', strokes = both || op == "S" || op == "s";
      if (strokes) use({"stroke", "w", "J", "j", "M", "d", "gs", "ri", "i"});
      if (both || !strokes) use({"fill", "gs", "ri", "i"});
      ++painted;
    } else if (!clips) {
      waste("path", static_cast<long>(path.size()));
      waste("painting");
    }
    path.clear();
    clips = false;
  }

  void handleObject(QPDFObjectHandle obj) override {
    if (!obj.isOperator()) {
      if (obj.isInlineImage()) return;
      ++operandCount;
      if (obj.isString()) emptyText = emptyText && obj.getStringValue().empty();
      if (obj.isArray()) {
        for (int i = 0; i < obj.getArrayNItems(); ++i) {
          QPDFObjectHandle e = obj.getArrayItem(i);
          if (e.isString()) emptyText = emptyText && e.getStringValue().empty();
        }
      }
      if (operands.size() < 2000) operands += (operands.empty() ? "" : " ") + obj.unparse();
      return;
    }
    run(obj.getOperatorValue());
    operands.clear();
    operandCount = 0;
    emptyText = true;
  }

  void run(const std::string& op) {
    auto g = operatorGroups().find(op);
    if (g == operatorGroups().end()) {
      ++unknown;
      return;
    }
    const std::string& group = g->second;
    ++counts[group][0];
    static const std::set<std::string> stroke = {"CS", "SC", "SCN", "G", "RG", "K"};
    if (group == "path") {
      path.push_back(op);
    } else if (group == "clipping") {
      clips = true;
    } else if (group == "painting") {
      endPath(op);
    } else if (group == "general_state" || group == "text_state") {
      set(op, operands, group);
    } else if (group == "colour") {
      std::string key = stroke.count(op) ? "stroke" : "fill";
      if (op == "CS" || op == "cs") {
        auto now = state.find(key + " space");
        if (now != state.end() && now->second.value == operands) waste(group);
        else if (now != state.end() && !now->second.used && !now->second.inherited) waste(group);
        state[key + " space"] = {operands, group, false, false};
        state[key] = Setting();
      } else {
        bool own = op.size() <= 2 && op != "SC" && op != "sc";
        if (own) state[key + " space"] = {op, group, true, false};
        else state[key + " space"].used = true;
        set(key, op + " " + operands, group);
      }
    } else if (op == "q") {
      saves.push_back({op, painted, changed});
      saved.push_back(state);
      for (auto& s : state) s.second.inherited = true;
    } else if (op == "Q") {
      restore();
    } else if (op == "cm") {
      if (operands == "1 0 0 1 0 0") waste(group);
      else ++changed;
    } else if (op == "BT") {
      shownAtBT = painted;
      position.clear();
    } else if (op == "ET") {
      if (shownAtBT == painted) waste(group, 2);
      waste("text_position", static_cast<long>(position.size()));
      position.clear();
    } else if (group == "text_position") {
      if (op == "Tm") {
        waste(group, static_cast<long>(position.size()));
        position.clear();
      }
      if (operands == "0 0") waste(group);
      else position.push_back(op);
    } else if (group == "text_showing") {
      text(!emptyText);
    } else if (op == "Do") {
      ++painted;
      useAll();
    } else if (op == "sh" || op == "EI") {
      ++painted;
      use({"gs", "ri", "i", "fill"});
    } else if (op == "BMC" || op == "BDC") {
      marked.push_back({op, painted, changed});
    } else if (op == "EMC") {
      if (marked.empty()) return;
      if (marked.back().marks == painted) waste(group, 2);
      marked.pop_back();
    } else if (op == "BX") {
      compat.push_back({op, unknown, 0});
    } else if (op == "EX") {
      if (compat.empty()) return;
      if (compat.back().marks == unknown) waste(group, 2);
      compat.pop_back();
    }
  }

  void handleEOF() override {}

  void finish() { drop(); }
};

int evWasted(const PfAtom& a, const Subject& s, const Events&, bool&) {
  if (!s.pageFacts || !s.pageFacts->obj.isDictionary()) return 0;
  Effort e;
  try {
    QPDFPageObjectHelper(s.pageFacts->obj).parseContents(&e);
  } catch (...) {
    return 0;
  }
  e.finish();
  const std::string& group = param(a, "operators");
  long all = 0, lost = 0;
  for (const auto& [g, n] : e.counts) {
    if (group != "all" && g != group) continue;
    all += n[0];
    lost += n[1];
  }
  return compare(Value(all ? 100.0 * static_cast<double>(std::min(lost, all)) / static_cast<double>(all) : 0.0), a);
}

int evLooksChanged(const PfAtom& a, const Subject& s, const Events& ev, bool&) {
  const PageFacts* p = s.pageFacts;
  if (!p || !ev.raster || !ev.originalRaster) return 0;
  double dpi = rasterResolution(*p, paramNum(a, "sample_resolution"));
  int w = 0, h = 0, w0 = 0, h0 = 0;
  std::string now, was;
  if (!ev.raster(p->page - 1, dpi, w, h, now)) return 0;
  if (!ev.originalRaster(p->page - 1, dpi, w0, h0, was) || w != w0 || h != h0) return compare(Value(100.0), a);
  size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
  if (w <= 0 || h <= 0 || now.size() < n * 3 || was.size() < n * 3) return 0;
  int limit = static_cast<int>(paramNum(a, "tolerance") * 2.55 + 0.5);
  auto near = [&](const std::string& in, size_t at, const std::string& of, int x, int y) {
    for (int dy = -1; dy <= 1; ++dy) {
      for (int dx = -1; dx <= 1; ++dx) {
        if (x + dx < 0 || y + dy < 0 || x + dx >= w || y + dy >= h) continue;
        size_t o = (static_cast<size_t>(y + dy) * static_cast<size_t>(w) + static_cast<size_t>(x + dx)) * 3;
        bool same = true;
        for (int c = 0; c < 3 && same; ++c) {
          same = std::abs(static_cast<int>(static_cast<unsigned char>(in[at + c])) - static_cast<int>(static_cast<unsigned char>(of[o + c]))) <= limit;
        }
        if (same) return true;
      }
    }
    return false;
  };
  size_t changed = 0;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      size_t at = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 3;
      if (!near(now, at, was, x, y) || !near(was, at, now, x, y)) ++changed;
    }
  }
  return compare(Value(100.0 * static_cast<double>(changed) / static_cast<double>(n)), a);
}

}

void registerEffortChecks(CheckTable& t) {
  t.add("page.looks_changed", evLooksChanged);
  t.add("page.wasted_operators", evWasted);
}

}
