#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageObjectHelper.hh>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "fixup.hh"
#include "fontworld.hh"
#include "passes.hh"
#include "profile_events.hh"
#include "util.hh"

namespace pdfa {
namespace {
using Obj = QPDFObjectHandle;

struct SpotInk {
  std::string name;
  Obj space;
  size_t at = 0, of = 1;
};

void spotsIn(Obj o, std::set<QPDFObjGen>& seen, std::map<std::string, SpotInk>& out, int depth) {
  if (depth > 24 || (o.isIndirect() && !seen.insert(o.getObjGen()).second)) return;
  static const std::set<std::string> known = {"/Cyan", "/Magenta", "/Yellow", "/Black", "/All", "/None"};
  if (o.isArray()) {
    int n = o.getArrayNItems();
    std::string family = n ? nameOf(o.getArrayItem(0)) : "";
    if (family == "/Separation" && n >= 4) {
      std::string k = nameOf(o.getArrayItem(1));
      if (!known.count(k)) out[k] = {k, o, 0, 1};
      return;
    }
    if (family == "/DeviceN" && n >= 4 && o.getArrayItem(1).isArray()) {
      Obj names = o.getArrayItem(1);
      for (int i = 0; i < names.getArrayNItems(); ++i) {
        std::string k = nameOf(names.getArrayItem(i));
        if (!known.count(k)) out.insert({k, {k, o, static_cast<size_t>(i), static_cast<size_t>(names.getArrayNItems())}});
      }
      return;
    }
    if (n > 64) return;
    for (int i = 0; i < n; ++i) spotsIn(o.getArrayItem(i), seen, out, depth + 1);
    return;
  }
  Obj d = o.isStream() ? o.getDict() : o;
  if (!d.isDictionary()) return;
  for (const std::string& k : d.getKeys()) {
    if (k != "/Parent" && k != "/P" && k != "/StructParent" && k != "/Annots" && k != "/Properties" && k != "/KuraMarks") spotsIn(d.getKey(k), seen, out, depth + 1);
  }
}

struct Sheet {
  double trim[4], bleed[4];
  double first = 0, length = 0, width = 0;
};

class MarkPen {
 public:
  std::string text;
  Obj spaces = Obj::newDictionary();

  static std::string num(double v) { return fmtFixed(v, 3); }
  void line(double x1, double y1, double x2, double y2) { text += num(x1) + " " + num(y1) + " m " + num(x2) + " " + num(y2) + " l S\n"; }
  void box(double x, double y, double w, double h) { text += num(x) + " " + num(y) + " " + num(w) + " " + num(h) + " re f\n"; }
  void ring(double x, double y, double r, const char* paint) {
    double k = r * 0.5523;
    text += num(x + r) + " " + num(y) + " m\n";
    double p[4][6] = {{r, k, k, r, 0, r}, {-k, r, -r, k, -r, 0}, {-r, -k, -k, -r, 0, -r}, {k, -r, r, -k, r, 0}};
    for (auto& c : p) {
      for (int i = 0; i < 6; ++i) text += num((i % 2 ? y : x) + c[i]) + " ";
      text += "c\n";
    }
    text += std::string(paint) + "\n";
  }
  void target(double x, double y, double r) {
    line(x - r, y, x + r, y);
    line(x, y - r, x, y + r);
    ring(x, y, r * 0.65, "S");
    ring(x, y, r * 0.3, "f");
    text += "q 0 SCN\n";
    line(x - r * 0.3, y, x + r * 0.3, y);
    line(x, y - r * 0.3, x, y + r * 0.3);
    text += "Q\n";
  }
  std::string ink(const SpotInk& s, double amount) {
    std::string key = "/S" + std::to_string(names_.emplace(s.name, names_.size()).first->second);
    spaces.replaceKey(key, s.space);
    std::string v = key + " cs";
    for (size_t i = 0; i < s.of; ++i) v += i == s.at ? " " + fmtFixed(amount, 2) : " 0";
    return v + " scn\n";
  }

 private:
  std::map<std::string, size_t> names_;
};

void corners(MarkPen& p, const Sheet& s, const double b[4], double length) {
  double out[4];
  for (int i = 0; i < 4; ++i) out[i] = std::max(s.first, std::fabs(s.bleed[i] - s.trim[i]));
  for (int side : {0, 2}) {
    double d = side ? 1 : -1, from = s.trim[side] + d * out[side];
    for (int j : {1, 3}) p.line(from, b[j], from + d * length, b[j]);
  }
  for (int side : {1, 3}) {
    double d = side == 3 ? 1 : -1, from = s.trim[side] + d * out[side];
    for (int j : {0, 2}) p.line(b[j], from, b[j], from + d * length);
  }
}

void doubles(MarkPen& p, const Sheet& s, const double start[4], double apart, bool centres) {
  double second[4];
  for (int i = 0; i < 4; ++i) {
    double bleed = std::fabs(s.bleed[i] - s.trim[i]);
    second[i] = s.trim[i] + (i < 2 ? -1 : 1) * (bleed > 0 ? bleed : apart);
  }
  Sheet from = s;
  from.first = 0;
  for (int i = 0; i < 4; ++i) from.bleed[i] = s.trim[i] + (i < 2 ? -1 : 1) * std::max(start[i], std::fabs(second[i] - s.trim[i]));
  corners(p, from, s.trim, s.length);
  corners(p, from, second, s.length);
  if (!centres) return;
  double midX = (s.trim[0] + s.trim[2]) / 2, midY = (s.trim[1] + s.trim[3]) / 2, half = s.length / 2;
  for (int side = 0; side < 4; ++side) {
    double d = side < 2 ? -1 : 1, near = from.bleed[side], far = near + d * s.length, bar = near + d * half;
    if (side % 2) {
      p.line(midX, near, midX, far);
      p.line(midX - s.length, bar, midX + s.length, bar);
    } else {
      p.line(near, midY, far, midY);
      p.line(bar, midY - s.length, bar, midY + s.length);
    }
  }
}

std::vector<std::string> barCells(MarkPen& p, const std::vector<SpotInk>& spots, bool tints) {
  std::vector<std::string> c;
  if (!tints) {
    for (const char* k : {"1 0 0 0 k\n", "0 1 0 0 k\n", "0 0 1 0 k\n", "0 0 0 1 k\n"}) c.push_back(k);
    for (const SpotInk& s : spots) c.push_back(p.ink(s, 1));
    for (const char* k : {"0 1 1 0 k\n", "1 0 1 0 k\n", "1 1 0 0 k\n"}) c.push_back(k);
  } else {
    for (const char* k : {".5 0 0 0 k\n", "0 .5 0 0 k\n", "0 0 .5 0 k\n", "0 0 0 .5 k\n"}) c.push_back(k);
    for (const SpotInk& s : spots) c.push_back(p.ink(s, 0.5));
    for (const char* k : {".5 .4 .4 0 k\n", "0 0 0 .25 k\n", "0 0 0 .75 k\n"}) c.push_back(k);
  }
  return c;
}
}

bool fixPageAddMarks(const FixupCtx& f) {
  bool trimMarks = f.flag("trim_marks"), bleedMarks = f.flag("bleed_marks"), targets = f.flag("registration"),
       bars = f.flag("colour_bars"), info = f.flag("page_info");
  if (!trimMarks && !bleedMarks && !targets && !bars && !info) {
    f.fail("no marks chosen");
    return true;
  }
  Obj layer = f.has("layer") ? findOrAddLayer(f.ctx, f.str("layer"), "") : Obj();
  Obj reg = f.ctx.pdf.makeIndirectObject(
      Obj::parse("[/Separation /All /DeviceCMYK << /FunctionType 2 /Domain [0 1] /C0 [0 0 0 0] /C1 [1 1 1 1] /N 1 >>]"));
  std::string file = f.ctx.opt.inputName.empty() ? f.ctx.opt.inputPath : f.ctx.opt.inputName;
  size_t cut = file.find_last_of("/\\");
  if (cut != std::string::npos) file = file.substr(cut + 1);
  std::string date = f.str("date"), now = pdfNow(f.ctx);
  if (date.empty() && now.size() >= 14) date = now.substr(2, 4) + "-" + now.substr(6, 2) + "-" + now.substr(8, 2) + " " + now.substr(10, 2) + ":" + now.substr(12, 2) + " UTC";
  int n = 0;
  for (size_t slot = 0; slot < f.pages.size(); ++slot) {
    QPDFPageObjectHelper& ph = f.pages[slot];
    Obj page = ph.getObjectHandle();
    double m[4], t[4], b[4], crop[4];
    if (!readBox(ph.getAttribute("/MediaBox", false), m) || !readBox(boxOnPage(ph, "TrimBox"), t)) continue;
    bool cropped = readBox(ph.getAttribute("/CropBox", false), crop);
    if (!cropped) std::copy(m, m + 4, crop);
    bool bled = readBox(ph.getAttribute("/BleedBox", false), b);
    if (!bled) std::copy(t, t + 4, b);
    for (double* box : {t, b, crop}) {
      for (int i : {0, 1}) {
        box[i] = std::max(box[i], m[i]);
        box[i + 2] = std::min(box[i + 2], m[i + 2]);
      }
    }
    for (int i : {0, 1}) {
      b[i] = std::min(b[i], t[i]);
      b[i + 2] = std::max(b[i + 2], t[i + 2]);
    }
    if (t[2] - t[0] < 1 || t[3] - t[1] < 1) continue;
    double unit = page.getKey("/UserUnit").isNumber() && page.getKey("/UserUnit").getNumericValue() > 0 ? page.getKey("/UserUnit").getNumericValue() : 1;
    Obj r = ph.getAttribute("/Rotate", false);
    int turn = r.isInteger() ? static_cast<int>(((r.getIntValue() % 360) + 360) % 360) / 90 : 0;
    Mat toPage;
    static const double kTurns[4][4] = {{1, 0, 0, 1}, {0, 1, -1, 0}, {-1, 0, 0, -1}, {0, -1, 1, 0}};
    toPage.a = kTurns[turn][0]; toPage.b = kTurns[turn][1]; toPage.c = kTurns[turn][2]; toPage.d = kTurns[turn][3];
    auto turned = [](const Mat& q, const double in[4], double out[4]) {
      double x1 = in[0] * q.a + in[1] * q.c, y1 = in[0] * q.b + in[1] * q.d, x2 = in[2] * q.a + in[3] * q.c, y2 = in[2] * q.b + in[3] * q.d;
      out[0] = std::min(x1, x2); out[1] = std::min(y1, y2); out[2] = std::max(x1, x2); out[3] = std::max(y1, y2);
    };
    Mat toView = toPage;
    std::swap(toView.b, toView.c);
    Sheet s;
    turned(toView, t, s.trim);
    turned(toView, b, s.bleed);
    s.first = f.num("offset") / unit;
    s.length = std::max(1.0, f.num("length") / unit);
    s.width = (f.num("line_width") > 0 ? f.num("line_width") : 0.25) / unit;
    double out[4], reach = s.length;
    for (int i = 0; i < 4; ++i) out[i] = std::max(s.first, std::fabs(s.bleed[i] - s.trim[i]));
    double cell = 14 / unit, letter = 6 / unit, gap = 4 / unit, radius = std::min(s.length / 2, 7 / unit);
    MarkPen p;
    p.spaces.replaceKey("/Reg", reg);
    p.text = "/Artifact << /Type /Page >> BDC\nq /Reg CS 1 SCN /Reg cs 1 scn " + fmtFixed(s.width, 4) + " w 0 J [] 0 d\n";
    const bool twice = f.str("style") == "double";
    if (twice) {
      double apart = s.first > 0 ? s.first : 72 / 25.4 * 3 / unit;
      for (int i = 0; i < 4; ++i) out[i] = std::max(out[i], std::fabs(s.bleed[i] - s.trim[i]) > 0 ? 0.0 : apart);
      if (trimMarks) doubles(p, s, out, apart, targets);
      if (trimMarks && targets) radius = s.length;
    } else if (trimMarks) {
      corners(p, s, s.trim, s.length);
    }
    bool bleeds = false;
    for (int i = 0; i < 4; ++i) bleeds = bleeds || std::fabs(s.bleed[i] - s.trim[i]) > 0.5 / unit;
    if (bleedMarks && bleeds && !(twice && trimMarks)) corners(p, s, s.bleed, s.length * 0.6);
    double midX = (s.trim[0] + s.trim[2]) / 2, midY = (s.trim[1] + s.trim[3]) / 2;
    if (targets && !(twice && trimMarks)) {
      p.target(midX, s.trim[1] - out[1] - radius, radius);
      p.target(midX, s.trim[3] + out[3] + radius, radius);
      p.target(s.trim[0] - out[0] - radius, midY, radius);
      p.target(s.trim[2] + out[2] + radius, midY, radius);
    }
    std::vector<SpotInk> spots;
    if (bars || info) {
      std::map<std::string, SpotInk> found;
      std::set<QPDFObjGen> seen;
      spotsIn(ph.getAttribute("/Resources", false), seen, found, 0);
      for (const auto& e : found) spots.push_back(e.second);
    }
    double left = s.trim[0] + gap, right = s.trim[2] - gap;
    if (bars) {
      double half = midX - (targets ? radius + gap : gap / 2) - left;
      for (bool tints : {false, true}) {
        std::vector<std::string> cells = barCells(p, spots, tints);
        double side = std::min(cell, half / static_cast<double>(cells.size()));
        if (side <= 0) continue;
        double x = tints ? right - side * static_cast<double>(cells.size()) : left, y = s.trim[3] + out[3];
        for (const std::string& c : cells) {
          p.text += c;
          p.box(x, y, side, cell);
          x += side;
        }
      }
      p.text += "/Reg cs 1 scn\n";
      reach = std::max(reach, cell);
    }
    if (info) {
      double y = s.trim[1] - out[1] - letter, x = left, half = midX - (targets ? radius + gap : gap / 2) - left;
      auto words = [&](const std::string& say, double at, double room) {
        std::string path;
        double w = drawnText(f.ctx, say, letter, path);
        if (path.empty() || w <= 0 || room <= 0) return;
        double fit = std::min(1.0, room / w);
        p.text += "q " + fmtFixed(fit, 4) + " 0 0 " + fmtFixed(fit, 4) + " " + MarkPen::num(at) + " " + MarkPen::num(y) + " cm\n" + path + "f\nQ\n";
      };
      std::string say = file.empty() ? "" : file + "   ";
      say += std::to_string(f.indexOf(slot) + 1) + " / " + std::to_string(std::max(f.pageCount, f.indexOf(slot) + 1));
      if (!date.empty()) say += "   " + date;
      words(say, x, half);
      std::vector<std::pair<std::string, std::string>> plates = {
          {"Cyan", "1 0 0 0 k\n"}, {"Magenta", "0 1 0 0 k\n"}, {"Yellow", "0 0 1 0 k\n"}, {"Black", "0 0 0 1 k\n"}};
      for (const SpotInk& i : spots) plates.push_back({i.name.substr(1), p.ink(i, 1)});
      x = midX + (targets ? radius + gap : gap / 2);
      double total = -2 * gap;
      std::string measured;
      for (const auto& e : plates) total += drawnText(f.ctx, e.first, letter, measured) + 2 * gap;
      double fit = std::min(1.0, (right - x) / std::max(total, 1.0));
      for (const auto& e : plates) {
        p.text += e.second;
        std::string path;
        double w = drawnText(f.ctx, e.first, letter, path);
        if (fit > 0 && !path.empty()) p.text += "q " + fmtFixed(fit, 4) + " 0 0 " + fmtFixed(fit, 4) + " " + MarkPen::num(x) + " " + MarkPen::num(y) + " cm\n" + path + "f\nQ\n";
        x += (w + 2 * gap) * std::max(fit, 0.0);
      }
      reach = std::max(reach, letter * 1.4);
    }
    p.text += "Q\nEMC\n";
    double need[4], grown[4], pageNeed[4];
    double edge = reach + gap;
    for (int i : {0, 1}) {
      need[i] = s.trim[i] - out[i] - edge;
      need[i + 2] = s.trim[i + 2] + out[i + 2] + edge;
    }
    turned(toPage, need, pageNeed);
    std::copy(crop, crop + 4, grown);
    if (f.flag("enlarge_media")) {
      for (int i : {0, 1}) {
        grown[i] = std::min(crop[i], pageNeed[i]);
        grown[i + 2] = std::max(crop[i + 2], pageNeed[i + 2]);
      }
      Obj whole = newBox(std::min(m[0], grown[0]), std::min(m[1], grown[1]), std::max(m[2], grown[2]), std::max(m[3], grown[3]));
      page.replaceKey("/MediaBox", whole);
      if (cropped) page.replaceKey("/CropBox", newBox(grown[0], grown[1], grown[2], grown[3]));
    }
    page.replaceKey("/TrimBox", newBox(t[0], t[1], t[2], t[3]));
    if (bled) page.replaceKey("/BleedBox", newBox(b[0], b[1], b[2], b[3]));
    if (page.hasKey("/ArtBox")) page.removeKey("/ArtBox");
    Obj res = Obj::newDictionary();
    res.replaceKey("/ColorSpace", p.spaces);
    Obj form = formOf(f.ctx, p.text, 1, 1, res);
    form.getDict().replaceKey("/BBox", newBox(need[0], need[1], need[2], need[3]));
    form.getDict().replaceKey("/Matrix", Obj::parse("[" + fmtFixed(toPage.a, 0) + " " + fmtFixed(toPage.b, 0) + " " + fmtFixed(toPage.c, 0) + " " + fmtFixed(toPage.d, 0) + " 0 0]"));
    if (layer.isInitialized() && layer.isDictionary()) form.getDict().replaceKey("/OC", layer);
    Obj own = ph.getAttribute("/Resources", true);
    if (!own.isDictionary()) {
      own = Obj::newDictionary();
      page.replaceKey("/Resources", own);
    }
    Obj xs = own.getKey("/XObject").isDictionary() ? own.getKey("/XObject").shallowCopy() : Obj::newDictionary();
    bool again = xs.hasKey("/KuraMarks");
    xs.replaceKey("/KuraMarks", form);
    own.replaceKey("/XObject", xs);
    if (!again) {
      double keep[4] = {std::min(crop[0], b[0]), std::min(crop[1], b[1]), std::max(crop[2], b[2]), std::max(crop[3], b[3])};
      if (cropped) {
        ph.addPageContents(Obj::newStream(&f.ctx.pdf, MarkPen::num(keep[0]) + " " + MarkPen::num(keep[1]) + " " + MarkPen::num(keep[2] - keep[0]) + " " +
                                                          MarkPen::num(keep[3] - keep[1]) + " re W n\n"), true);
      }
      drawOver(f.ctx, ph, "/KuraMarks Do\n");
    }
    ++n;
  }
  if (n) f.note("added printer's marks on " + std::to_string(n) + " page(s)");
  return true;
}

namespace {
std::vector<SpotInk> spotsOnPage(const FixupCtx& f, int pageNo) {
  std::vector<SpotInk> out;
  for (size_t slot = 0; slot < f.pages.size(); ++slot) {
    if (f.indexOf(slot) + 1 != pageNo) continue;
    std::map<std::string, SpotInk> found;
    std::set<QPDFObjGen> seen;
    spotsIn(f.pages[slot].getAttribute("/Resources", false), seen, found, 0);
    for (const auto& e : found) out.push_back(e.second);
  }
  return out;
}

Obj markForm(const FixupCtx& f, const MarkPen& p, double w, double h) {
  Obj res = Obj::newDictionary();
  res.replaceKey("/ColorSpace", p.spaces);
  return formOf(f.ctx, "/Artifact BMC\nq\n" + p.text + "Q\nEMC\n", w, h, res);
}
}

bool fixPlaceColourBar(const FixupCtx& f) {
  const double w0 = f.num("width"), h0 = f.num("height");
  if (w0 <= 0 || h0 <= 0) {
    f.fail("no size given");
    return true;
  }
  int n = placeStamp(f, [&](int pageNo, double& w, double& h) {
    w = w0;
    h = h0;
    MarkPen p;
    std::vector<SpotInk> spots = spotsOnPage(f, pageNo);
    std::vector<std::string> cells = barCells(p, spots, false);
    if (f.flag("tints")) {
      for (const std::string& c : barCells(p, spots, true)) cells.push_back(c);
    }
    const double side = w / static_cast<double>(cells.size());
    for (size_t i = 0; i < cells.size(); ++i) {
      p.text += cells[i];
      p.box(side * static_cast<double>(i), 0, side, h);
    }
    return markForm(f, p, w, h);
  }, "/KuraColourBar", 1, true);
  if (n) f.note("placed a colour bar on " + std::to_string(n) + " page(s)");
  else f.fail("no page was chosen");
  return true;
}

bool fixPlaceInkNames(const FixupCtx& f) {
  const double size = f.num("size") > 0 ? f.num("size") : 6;
  const bool stacked = f.flag("stacked");
  int n = placeStamp(f, [&](int pageNo, double& w, double& h) {
    MarkPen p;
    std::vector<std::pair<std::string, std::string>> plates = {
        {"Cyan", "1 0 0 0 k\n"}, {"Magenta", "0 1 0 0 k\n"}, {"Yellow", "0 0 1 0 k\n"}, {"Black", "0 0 0 1 k\n"}};
    for (const SpotInk& i : spotsOnPage(f, pageNo)) plates.push_back({i.name.substr(1), p.ink(i, 1)});
    const double row = size * 1.3;
    h = stacked ? row * static_cast<double>(plates.size()) : row;
    w = 0;
    double x = 0, y = h - row + size * 0.3;
    for (const auto& e : plates) {
      std::string path;
      const double wide = drawnText(f.ctx, e.first, size, path);
      if (path.empty()) continue;
      p.text += e.second + "q 1 0 0 1 " + MarkPen::num(x) + " " + MarkPen::num(y) + " cm\n" + path + "f\nQ\n";
      w = std::max(w, x + wide);
      if (stacked) y -= row;
      else x += wide + size;
    }
    return markForm(f, p, w, h);
  }, "/KuraInkNames", 1, true);
  if (n) f.note("wrote the names of the inks on " + std::to_string(n) + " page(s)");
  else f.fail("no page was chosen");
  return true;
}
}
