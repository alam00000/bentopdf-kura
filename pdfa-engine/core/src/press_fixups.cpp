#include <qpdf/Buffer.hh>
#include <qpdf/Pl_Buffer.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageObjectHelper.hh>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "fixup.hh"
#include "passes.hh"
#include "util.hh"

namespace pdfa {
namespace {
using Obj = QPDFObjectHandle;
using Table = std::vector<double>;

std::shared_ptr<Table> toneTable(std::vector<std::pair<double, double>> p) {
  constexpr int n = 1025;
  std::stable_sort(p.begin(), p.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<std::pair<double, double>> q;
  for (const auto& v : p) {
    if (!q.empty() && v.first - q.back().first < 1e-6) q.back() = v;
    else q.push_back(v);
  }
  auto out = std::make_shared<Table>(n);
  if (q.size() < 2) {
    for (int i = 0; i < n; ++i) (*out)[i] = q.empty() ? i / double(n - 1) : q[0].second;
    return out;
  }
  std::vector<double> d, m;
  for (size_t i = 0; i + 1 < q.size(); ++i) d.push_back((q[i + 1].second - q[i].second) / (q[i + 1].first - q[i].first));
  m.push_back(d[0]);
  for (size_t i = 0; i + 1 < d.size(); ++i) m.push_back(d[i] * d[i + 1] <= 0 ? 0 : (d[i] + d[i + 1]) / 2);
  m.push_back(d.back());
  for (size_t i = 0; i < d.size(); ++i) {
    if (d[i] == 0) {
      m[i] = m[i + 1] = 0;
      continue;
    }
    const double a = m[i] / d[i], b = m[i + 1] / d[i], s = a * a + b * b;
    if (s > 9) m[i] = 3 / std::sqrt(s) * a * d[i], m[i + 1] = 3 / std::sqrt(s) * b * d[i];
  }
  size_t k = 0;
  for (int i = 0; i < n; ++i) {
    const double x = i / double(n - 1);
    double y;
    if (x <= q.front().first) y = q.front().second;
    else if (x >= q.back().first) y = q.back().second;
    else {
      while (x > q[k + 1].first) ++k;
      const double h = q[k + 1].first - q[k].first, t = (x - q[k].first) / h, u = 1 - t;
      y = q[k].second * (1 + 2 * t) * u * u + m[k] * h * t * u * u + q[k + 1].second * t * t * (3 - 2 * t) - m[k + 1] * h * t * t * u;
    }
    (*out)[i] = std::clamp(y, 0.0, 1.0);
  }
  return out;
}

double through(const Table& t, double v) {
  const double at = std::clamp(v, 0.0, 1.0) * static_cast<double>(t.size() - 1);
  const size_t i = std::min(static_cast<size_t>(at), t.size() - 2);
  return t[i] + (t[i + 1] - t[i]) * (at - static_cast<double>(i));
}

std::vector<std::string> channelsOf(const ColorValue& s, int n) {
  if (s.family == "/Lab") return {"lightness", "a", "b"};
  if (s.family == "/Separation" || s.family == "/DeviceN") {
    static const std::map<std::string, std::string> process = {{"/Cyan", "cyan"}, {"/Magenta", "magenta"}, {"/Yellow", "yellow"}, {"/Black", "black"}};
    std::vector<std::string> out;
    for (const std::string& c : s.colorants) {
      auto it = process.find(c);
      out.push_back(it != process.end() ? it->second : c == "/All" || c == "/None" || c.size() < 2 ? "" : "spot " + c.substr(1));
    }
    return out;
  }
  if (n == 1) return {"gray"};
  if (n == 3) return {"red", "green", "blue"};
  if (n == 4) return {"cyan", "magenta", "yellow", "black"};
  return {};
}

bool fixColorCurves(const FixupCtx& f) {
  std::map<std::string, std::shared_ptr<Table>> curves;
  for (const std::string& entry : fixParamList(f.fix, "curves")) {
    const size_t cut = entry.rfind('=');
    std::vector<std::pair<double, double>> points;
    bool bad = cut == std::string::npos, straight = true;
    std::istringstream in(bad ? "" : entry.substr(cut + 1));
    for (std::string w; in >> w;) {
      char *mid = nullptr, *end = nullptr;
      const double x = std::strtod(w.c_str(), &mid);
      const double y = *mid == ':' ? std::strtod(mid + 1, &end) : 0;
      if (*mid != ':' || end == mid + 1 || *end || !std::isfinite(x) || !std::isfinite(y)) bad = true;
      points.push_back({std::clamp(x / 100, 0.0, 1.0), std::clamp(y / 100, 0.0, 1.0)});
      straight = straight && std::fabs(x - y) < 1e-6;
    }
    if (bad || points.empty()) {
      f.fail("the curve \"" + entry + "\" was not understood");
      return true;
    }
    std::string name = entry.substr(0, cut);
    while (!name.empty() && name.back() == ' ') name.pop_back();
    if (!straight) curves[name.compare(0, 5, "spot ") == 0 ? name : lowerAscii(name)] = toneTable(points);
  }
  auto curve = [&](const std::string& name) {
    auto it = curves.find(name);
    return it == curves.end() ? nullptr : it->second;
  };
  static const std::map<std::string, std::string> groups = {{"red", "rgb"}, {"green", "rgb"}, {"blue", "rgb"}, {"cyan", "cmyk"},
                                                            {"magenta", "cmyk"}, {"yellow", "cmyk"}, {"black", "cmyk"}};
  std::set<std::string> failures;
  const int n = curves.empty() ? 0 : remakeSpaces(f.ctx, [&](const ColorValue& space, int comps, SpaceTarget& t) {
    const std::vector<std::string> names = channelsOf(space, comps);
    if (static_cast<int>(names.size()) != comps) return false;
    std::vector<std::pair<std::shared_ptr<Table>, std::shared_ptr<Table>>> use;
    bool any = false;
    for (const std::string& c : names) {
      std::shared_ptr<Table> one = curve(c), all;
      auto g = groups.find(c);
      if (g != groups.end()) all = curve(g->second);
      if (!one && c.compare(0, 5, "spot ") == 0) one = curve("spots");
      use.push_back({one, all});
      any = any || one || all;
    }
    if (!any) return false;
    const bool lab = space.family == "/Lab";
    t.n = comps;
    t.space = space.space.isName() || space.space.isIndirect() ? space.space : f.ctx.pdf.makeIndirectObject(space.space);
    t.conv = [use, lab](const double* in, double* out) {
      for (size_t c = 0; c < use.size(); ++c) {
        const double lo = lab && c ? -128 : 0, hi = !lab ? 1 : c ? 127 : 100;
        double v = (in[c] - lo) / (hi - lo);
        if (use[c].first) v = through(*use[c].first, v);
        if (use[c].second) v = through(*use[c].second, v);
        out[c] = use[c].first || use[c].second ? lo + v * (hi - lo) : in[c];
      }
      return true;
    };
    return true;
  }, failures);
  if (n) f.note("changed the tones of " + std::to_string(n) + " colour(s) and image(s)");
  else f.fail(curves.empty() ? "every curve is straight" : "no colour uses these channels");
  for (const std::string& why : failures) f.ctx.issue("FIX_INCOMPLETE", f.fix.id + ": " + why, false);
  return true;
}

bool fixProcessToDevicen(const FixupCtx& f) {
  Obj fn = Obj::newStream(&f.ctx.pdf, "{ }");
  for (auto [k, v] : {std::pair{"/FunctionType", "4"}, {"/Domain", "[0 1 0 1 0 1 0 1]"}, {"/Range", "[0 1 0 1 0 1 0 1]"}}) fn.getDict().replaceKey(k, Obj::parse(v));
  Obj four = Obj::parse("[/DeviceN [/Cyan /Magenta /Yellow /Black] /DeviceCMYK]");
  four.appendItem(f.ctx.pdf.makeIndirectObject(fn));
  four = f.ctx.pdf.makeIndirectObject(four);
  ColorValue solid;
  solid.family = "/DeviceCMYK";
  solid.values = {0, 0, 0, 1};
  Obj black;
  std::set<std::string> failures;
  const int n = remakeSpaces(f.ctx, [&](const ColorValue& space, int, SpaceTarget& t) {
    if (space.family == "/DeviceCMYK") {
      t.n = 4;
      t.space = four;
      t.conv = [](const double* in, double* out) {
        std::copy(in, in + 4, out);
        return true;
      };
      return true;
    }
    if (space.family != "/DeviceGray" || !f.flag("gray")) return false;
    if (!black.isInitialized()) black = separationSpace(f.ctx, "Black", solid);
    t.n = 1;
    t.space = black;
    t.conv = [](const double* in, double* out) {
      out[0] = 1 - in[0];
      return true;
    };
    return true;
  }, failures);
  if (n) f.note("wrote " + std::to_string(n) + " process colour(s) and image(s) as single inks");
  else f.fail("no process colour is in use");
  for (const std::string& why : failures) f.ctx.issue("FIX_INCOMPLETE", f.fix.id + ": " + why, false);
  return true;
}

double paperOf(const std::string& family, size_t c) { return family == "/DeviceCMYK" ? 0 : family == "/Lab" ? (c ? 0 : 100) : 1; }

ColorValue tintOf(const ColorValue& c, double t) {
  ColorValue out = c;
  for (size_t i = 0; i < out.values.size(); ++i) out.values[i] = paperOf(c.family, i) + t * (c.values[i] - paperOf(c.family, i));
  return out;
}

bool isTintOf(const ColorValue& v, const ColorValue& of, bool tints) {
  if (v.family != of.family || v.values.size() != of.values.size()) return false;
  size_t at = 0;
  for (size_t i = 0; i < of.values.size(); ++i) {
    if (std::fabs(of.values[i] - paperOf(of.family, i)) > std::fabs(of.values[at] - paperOf(of.family, at))) at = i;
  }
  const double full = of.values[at] - paperOf(of.family, at);
  const double t = tints && std::fabs(full) > 1e-6 ? std::clamp((v.values[at] - paperOf(of.family, at)) / full, 0.0, 1.0) : 1;
  const ColorValue want = tintOf(of, t);
  const double near = v.family == "/Lab" ? 0.25 : 0.0025;
  for (size_t i = 0; i < v.values.size(); ++i) {
    if (std::fabs(v.values[i] - want.values[i]) > near) return false;
  }
  return true;
}

bool fixColorSnap(const FixupCtx& f) {
  struct Aim {
    ColorValue look;
    std::string spot;
    Obj space;
    double tint;
    double lab[3];
  };
  const bool tints = f.flag("tints"), pictures = f.flag("images");
  std::vector<Aim> aims;
  std::vector<ColorValue> set;
  for (const std::string& entry : fixParamList(f.fix, "to")) {
    ColorValue look;
    std::string spot, text = entry;
    if (entry.compare(0, 5, "spot ") == 0) {
      const size_t cut = entry.rfind('=');
      if (cut != std::string::npos) spot = entry.substr(5, cut - 5), text = entry.substr(cut + 1);
      while (!spot.empty() && spot.back() == ' ') spot.pop_back();
    }
    if (!parseColorText(text, look) || (entry.compare(0, 5, "spot ") == 0 && spot.empty())) {
      f.fail("colour \"" + entry + "\" not understood");
      return true;
    }
    Obj space = spot.empty() ? Obj() : separationSpace(f.ctx, spot, look);
    if (spot.empty()) set.push_back(look);
    for (int k = 100; k >= (tints ? 1 : 100); --k) {
      Aim a{look, spot, space, k / 100.0, {}};
      if (colorValueToLab(tintOf(look, a.tint), a.lab)) aims.push_back(a);
    }
  }
  const double most = f.num("max_delta_e");
  std::map<std::pair<std::string, std::vector<double>>, const Aim*> known;
  RemapHow how;
  how.iccImages = pictures;
  how.fromBlack = true;
  const unsigned images = ColorRule::kImageLossy | ColorRule::kImageLossless;
  const std::string& which = f.str("objects");
  const int n = remapContentColors(f.ctx, [&](const ColorValue& in, unsigned cls, ColorValue& out) {
    const bool image = cls & images;
    if (image && !pictures) return false;
    if ((which == "text" && cls != ColorRule::kText) || (which == "vector" && cls != ColorRule::kVector)) return false;
    if (in.family == "/Separation" || in.family == "/DeviceN" || in.family == "/Indexed") return false;
    ColorValue white = in;
    for (size_t i = 0; i < in.values.size(); ++i) white.values[i] = paperOf(in.values.size() == 4 ? "/DeviceCMYK" : in.family, i);
    if (isTintOf(in, white, false)) return false;
    for (const ColorValue& s : set) {
      if (isTintOf(in, s, tints)) return false;
    }
    auto key = std::make_pair(in.family + (in.space.isInitialized() ? in.space.unparse() : ""), in.values);
    auto it = known.find(key);
    if (it == known.end()) {
      double lab[3], near = most;
      const Aim* best = nullptr;
      if (colorValueToLab(in, lab)) {
        for (const bool whole : {true, false}) {
          if (best) break;
          for (const Aim& a : aims) {
            if ((a.tint == 1) != whole) continue;
            const double d = deltaE2000(lab, a.lab);
            if (d > near || (best && d >= near)) continue;
            near = d;
            best = &a;
          }
        }
      }
      if (known.size() > 100000) known.clear();
      it = known.emplace(key, best).first;
    }
    if (!it->second) return false;
    const Aim& a = *it->second;
    if (image) {
      const ColorValue look = tintOf(a.look, a.tint);
      out.family = in.family;
      if (look.family == in.family) out.values = look.values;
      else if (!colorValueToProcess(look, static_cast<int>(in.values.size()), out.values)) return false;
      return true;
    }
    if (a.spot.empty()) {
      out = tintOf(a.look, a.tint);
      if (out.family == "/Lab") out.space = familySpace(out);
    } else {
      out.space = a.space;
      out.values = {a.tint};
    }
    return true;
  }, how);
  if (n) f.note("moved " + std::to_string(n) + " colour(s) to the set");
  else f.fail("no colour is close enough to the set");
  return true;
}

bool fixColorLineAsFill(const FixupCtx& f) {
  RemapHow how;
  how.fromBlack = true;
  how.follow = f.str("take") == "line" ? -1 : 1;
  const int n = remapContentColors(f.ctx, [](const ColorValue&, unsigned, ColorValue&) { return false; }, how);
  if (n) f.note("gave " + std::to_string(n) + " object(s) one colour for fill and line");
  else f.fail("no object has a line in another colour than its fill");
  return true;
}

std::string addForm(QPDFPageObjectHelper& ph, const std::string& base, Obj form) {
  Obj res = ph.getAttribute("/Resources", true);
  if (!res.isDictionary()) res = Obj::newDictionary(), ph.getObjectHandle().replaceKey("/Resources", res);
  Obj xs = res.getKey("/XObject").isDictionary() ? res.getKey("/XObject").shallowCopy() : Obj::newDictionary();
  std::string name = base;
  for (int i = 2; xs.hasKey(name); ++i) name = base + std::to_string(i);
  xs.replaceKey(name, form);
  res.replaceKey("/XObject", xs);
  return name;
}

bool fixPageHems(const FixupCtx& f) {
  int done = 0;
  for (size_t slot = 0; slot < f.pages.size(); ++slot) {
    QPDFPageObjectHelper& ph = f.pages[slot];
    Obj page = ph.getObjectHandle();
    double t[4], m[4], c[4];
    if (!readBox(boxOnPage(ph, "TrimBox"), t) || !readBox(ph.getAttribute("/MediaBox", false), m)) continue;
    const double unit = page.getKey("/UserUnit").isNumber() && page.getKey("/UserUnit").getNumericValue() > 0 ? page.getKey("/UserUnit").getNumericValue() : 1;
    const char* sides[4] = {"left", "bottom", "right", "top"};
    double amount[4];
    for (int i = 0; i < 4; ++i) {
      const char* name = sides[(i + 4 - quarterTurns(ph)) % 4];
      amount[i] = std::clamp(f.num(f.has(name) ? name : "amount") / unit, 0.0, i % 2 ? t[3] - t[1] : t[2] - t[0]);
    }
    if (*std::max_element(amount, amount + 4) <= 0) continue;
    Pl_Buffer all("hem");
    ph.pipeContents(&all);
    all.finish();
    const std::string body = all.getString();
    Obj res = ph.getAttribute("/Resources", true);
    Obj form = formOf(f.ctx, "/Artifact BMC\n" + body + "\nEMC\n", 1, 1, res.isDictionary() ? res.shallowCopy() : Obj());
    form.getDict().replaceKey("/BBox", newBox(t[0], t[1], t[2], t[3]));
    Obj group = page.getKey("/Group");
    if (group.isDictionary()) form.getDict().replaceKey("/Group", group);
    const std::string name = addForm(ph, "/KuraHem", form);
    std::string strips;
    for (int row = -1; row <= 1; ++row) {
      for (int col = -1; col <= 1; ++col) {
        const double w = col < 0 ? amount[0] : col > 0 ? amount[2] : 1, h = row < 0 ? amount[1] : row > 0 ? amount[3] : 1;
        if ((!row && !col) || w <= 0 || h <= 0) continue;
        const double lap = 0.25 / unit;
        const double x1 = col < 0 ? t[0] - w : col > 0 ? t[2] - lap : t[0], x2 = col < 0 ? t[0] + lap : col > 0 ? t[2] + w : t[2];
        const double y1 = row < 0 ? t[1] - h : row > 0 ? t[3] - lap : t[1], y2 = row < 0 ? t[1] + lap : row > 0 ? t[3] + h : t[3];
        const double mx = col < 0 ? 2 * t[0] : 2 * t[2], my = row < 0 ? 2 * t[1] : 2 * t[3];
        strips += "q " + fmtFixed(x1, 4) + " " + fmtFixed(y1, 4) + " " + fmtFixed(x2 - x1, 4) + " " + fmtFixed(y2 - y1, 4) + " re W n " +
                  fmtCm(col ? -1 : 1, 0, 0, row ? -1 : 1, col ? mx : 0, row ? my : 0) + " " + name + " Do Q\n";
      }
    }
    drawOver(f.ctx, ph, "Q\n");
    ph.addPageContents(Obj::newStream(&f.ctx.pdf, "/Artifact BMC\n" + strips + "EMC\nq " + fmtFixed(t[0], 4) + " " + fmtFixed(t[1], 4) + " " +
                                                      fmtFixed(t[2] - t[0], 4) + " " + fmtFixed(t[3] - t[1], 4) + " re W n\n"), true);
    const double b[4] = {t[0] - amount[0], t[1] - amount[1], t[2] + amount[2], t[3] + amount[3]};
    const bool cropped = readBox(ph.getAttribute("/CropBox", false), c);
    if (cropped) page.replaceKey("/CropBox", newBox(std::min(c[0], b[0]), std::min(c[1], b[1]), std::max(c[2], b[2]), std::max(c[3], b[3])));
    page.replaceKey("/MediaBox", newBox(std::min(m[0], b[0]), std::min(m[1], b[1]), std::max(m[2], b[2]), std::max(m[3], b[3])));
    page.replaceKey("/BleedBox", newBox(b[0], b[1], b[2], b[3]));
    page.replaceKey("/TrimBox", newBox(t[0], t[1], t[2], t[3]));
    ++done;
  }
  if (done) f.note("added hems on " + std::to_string(done) + " page(s)");
  else f.fail("no side has a width");
  return true;
}

bool fixPlaceHoles(const FixupCtx& f) {
  ColorValue look;
  if (!parseColorText(f.str("color"), look)) look = {"/DeviceCMYK", {}, {0, 0, 0, 1}, {}};
  const std::string sides = lowerAscii(f.str("sides")), style = f.str("style");
  auto wanted = [&](const char* side) { return sides.empty() || sides.find("all") != std::string::npos || sides.find(side) != std::string::npos; };
  Obj layer = f.has("layer") ? findOrAddLayer(f.ctx, f.str("layer"), f.str("processing_step")) : Obj();
  Obj spot = f.has("spot") ? separationSpace(f.ctx, f.str("spot"), look) : Obj();
  int pages = 0, holes = 0;
  for (size_t slot = 0; slot < f.pages.size(); ++slot) {
    if (!pageWanted(f.str("pages"), f.indexOf(slot) + 1, f.pageCount)) continue;
    QPDFPageObjectHelper& ph = f.pages[slot];
    Obj page = ph.getObjectHandle();
    double b[4];
    if (!readBox(boxOnPage(ph, boxKey(f.str("relative_to"))), b)) continue;
    const double unit = page.getKey("/UserUnit").isNumber() && page.getKey("/UserUnit").getNumericValue() > 0 ? page.getKey("/UserUnit").getNumericValue() : 1;
    const double inset = f.num("inset") / unit, corner = (f.has("from_corner") ? f.num("from_corner") : f.num("inset")) / unit;
    const double r = f.num("diameter") / 2 / unit, step = f.num("spacing") / unit;
    if (r <= 0) continue;
    std::vector<std::pair<double, double>> at;
    const char* names[4] = {"left", "bottom", "right", "top"};
    for (int i = 0; i < 4; ++i) {
      if (!wanted(names[(i + 4 - quarterTurns(ph)) % 4])) continue;
      const bool upright = i % 2 == 0;
      const double from = b[upright ? 1 : 0] + corner, to = b[upright ? 3 : 2] - corner;
      const double level = i < 2 ? b[i] + inset : b[i] - inset;
      if (to < from) continue;
      int n = static_cast<int>(f.num("count"));
      if (n <= 0) n = step > 0 ? static_cast<int>(std::ceil((to - from) / step - 1e-6)) + 1 : 2;
      n = std::clamp(n, 1, 2000);
      for (int k = 0; k < n; ++k) {
        const double along = n == 1 ? (from + to) / 2 : from + (to - from) * k / (n - 1);
        const std::pair<double, double> p = upright ? std::pair{level, along} : std::pair{along, level};
        if (std::none_of(at.begin(), at.end(), [&](const auto& q) { return std::hypot(q.first - p.first, q.second - p.second) < r / 2; })) at.push_back(p);
      }
    }
    if (at.empty()) continue;
    std::string text = "/Artifact BMC\nq ";
    const bool filled = style == "dot";
    if (spot.isInitialized()) text += std::string("/Ink ") + (filled ? "cs 1 scn " : "CS 1 SCN ");
    else text += fillOp(look, !filled) + " ";
    text += fmtFixed(std::max(f.num("line_width"), 0.05) / unit, 4) + " w [] 0 d\n";
    const double k = r * 0.5523;
    auto n4 = [](double v) { return fmtFixed(v, 4) + " "; };
    for (const auto& [x, y] : at) {
      if (style != "cross") {
        text += n4(x + r) + n4(y) + "m " + n4(x + r) + n4(y + k) + n4(x + k) + n4(y + r) + n4(x) + n4(y + r) + "c " + n4(x - k) + n4(y + r) +
                n4(x - r) + n4(y + k) + n4(x - r) + n4(y) + "c " + n4(x - r) + n4(y - k) + n4(x - k) + n4(y - r) + n4(x) + n4(y - r) + "c " +
                n4(x + k) + n4(y - r) + n4(x + r) + n4(y - k) + n4(x + r) + n4(y) + "c h " + (filled ? "f\n" : "S\n");
      }
      if (style == "cross" || style == "target") {
        const double reach = style == "cross" ? r : r * 1.4;
        text += n4(x - reach) + n4(y) + "m " + n4(x + reach) + n4(y) + "l " + n4(x) + n4(y - reach) + "m " + n4(x) + n4(y + reach) + "l S\n";
      }
    }
    Obj res = Obj::newDictionary();
    if (spot.isInitialized()) {
      Obj spaces = Obj::newDictionary();
      spaces.replaceKey("/Ink", spot);
      res.replaceKey("/ColorSpace", spaces);
    }
    Obj form = formOf(f.ctx, text + "Q\nEMC\n", 1, 1, res);
    double m[4];
    readBox(ph.getAttribute("/MediaBox", false), m);
    form.getDict().replaceKey("/BBox", newBox(m[0], m[1], m[2], m[3]));
    if (layer.isInitialized()) form.getDict().replaceKey("/OC", layer);
    const std::string name = addForm(ph, "/KuraHoles", form);
    drawOver(f.ctx, ph, name + " Do\n");
    holes += static_cast<int>(at.size());
    ++pages;
  }
  if (pages) f.note("marked " + std::to_string(holes) + " hole(s) on " + std::to_string(pages) + " page(s)");
  else f.fail("no hole fits on the page");
  return true;
}
}

FixFn findPressFix(const std::string& id) {
  static const std::map<std::string, FixFn> table = {
      {"color.curves", fixColorCurves},
      {"color.line_as_fill", fixColorLineAsFill},
      {"color.process_to_devicen", fixProcessToDevicen},
      {"color.snap", fixColorSnap},
      {"page.add_hems", fixPageHems},
      {"place.colour_bar", fixPlaceColourBar},
      {"place.holes", fixPlaceHoles},
      {"place.ink_names", fixPlaceInkNames},
  };
  auto it = table.find(id);
  return it == table.end() ? nullptr : it->second;
}
}
