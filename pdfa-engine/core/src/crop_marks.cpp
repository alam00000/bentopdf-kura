#include <qpdf/QPDFPageObjectHelper.hh>

#include <algorithm>
#include <array>
#include <cmath>
#include <set>
#include <string>
#include <vector>

#include "content_ops.hh"
#include "passes.hh"

namespace pdfa {
namespace {
constexpr double kThin = 2, kShortest = 4, kLongest = 100, kFarthest = 45, kSame = 0.6, kUneven = 3;
constexpr size_t kMostLines = 6000;

struct Line {
  double at = 0, from = 0, to = 0;
};

struct Corner {
  double x = 0, y = 0, gap = 0;
};

struct Lines {
  std::vector<Line> upright, level;

  void add(double x0, double y0, double x1, double y1) {
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    double w = x1 - x0, h = y1 - y0;
    if (w <= kThin && h >= kShortest && h <= kLongest) upright.push_back({(x0 + x1) / 2, y0, y1});
    if (h <= kThin && w >= kShortest && w <= kLongest) level.push_back({(y0 + y1) / 2, x0, x1});
  }
};

class LineFinder {
 public:
  LineFinder(Lines& out) : out_(out) {}

  void run(QPDFObjectHandle content, QPDFObjectHandle res, const Mat& start, int depth) {
    ContentOps found;
    try {
      QPDFObjectHandle::parseContentStream(content, &found);
    } catch (...) {
      return;
    }
    struct State {
      Mat m;
      double width = 1;
    };
    State now{start, 1};
    std::vector<State> saved;
    struct Seg {
      double x0, y0, x1, y1;
    };
    std::vector<Seg> path;
    double sx = 0, sy = 0, cx = 0, cy = 0;
    auto put = [&](const Mat& m, double x, double y, double& ox, double& oy) {
      ox = m.a * x + m.c * y + m.e;
      oy = m.b * x + m.d * y + m.f;
    };
    auto line = [&](double x0, double y0, double x1, double y1) {
      Seg s;
      put(now.m, x0, y0, s.x0, s.y0);
      put(now.m, x1, y1, s.x1, s.y1);
      path.push_back(s);
    };
    for (const ContentOp& o : found.ops) {
      const std::string& op = o.op;
      const std::vector<double>& n = o.n;
      if (op == "q") {
        saved.push_back(now);
      } else if (op == "Q") {
        if (!saved.empty()) {
          now = saved.back();
          saved.pop_back();
        }
      } else if (op == "cm" && n.size() == 6) {
        Mat k{n[0], n[1], n[2], n[3], n[4], n[5]};
        now.m = mul(k, now.m);
      } else if (op == "w" && !n.empty()) {
        now.width = n[0];
      } else if (op == "m" && n.size() == 2) {
        sx = cx = n[0];
        sy = cy = n[1];
      } else if (op == "l" && n.size() == 2) {
        line(cx, cy, n[0], n[1]);
        cx = n[0];
        cy = n[1];
      } else if ((op == "c" && n.size() == 6) || ((op == "v" || op == "y") && n.size() == 4)) {
        cx = n[n.size() - 2];
        cy = n[n.size() - 1];
      } else if (op == "h") {
        line(cx, cy, sx, sy);
        cx = sx;
        cy = sy;
      } else if (op == "re" && n.size() == 4) {
        line(n[0], n[1], n[0] + n[2], n[1]);
        line(n[0] + n[2], n[1], n[0] + n[2], n[1] + n[3]);
        line(n[0] + n[2], n[1] + n[3], n[0], n[1] + n[3]);
        line(n[0], n[1] + n[3], n[0], n[1]);
      } else if (op == "S" || op == "s" || op == "B" || op == "B*" || op == "b" || op == "b*") {
        double wide = now.width * std::sqrt(std::fabs(now.m.a * now.m.d - now.m.b * now.m.c));
        if (wide <= kThin) {
          for (const Seg& s : path) out_.add(s.x0, s.y0, s.x1, s.y1);
        }
        path.clear();
      } else if (op == "f" || op == "F" || op == "f*") {
        if (path.size() >= 3 && path.size() <= 5) {
          double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
          for (const Seg& s : path) {
            x0 = std::min({x0, s.x0, s.x1});
            x1 = std::max({x1, s.x0, s.x1});
            y0 = std::min({y0, s.y0, s.y1});
            y1 = std::max({y1, s.y0, s.y1});
          }
          out_.add(x0, y0, x1, y1);
        }
        path.clear();
      } else if (op == "n") {
        path.clear();
      } else if (op == "Do" && depth < 8 && res.isDictionary()) {
        QPDFObjectHandle all = res.getKey("/XObject"), x = all.isDictionary() ? all.getKey(o.name) : QPDFObjectHandle::newNull();
        if (!x.isStream() || !nameIs(x.getDict().getKey("/Subtype"), "/Form")) continue;
        QPDFObjectHandle own = x.getDict().getKey("/Resources");
        run(x, own.isDictionary() ? own : res, mul(matrixOf(x.getDict().getKey("/Matrix")), now.m), depth + 1);
      }
      if (out_.upright.size() > kMostLines || out_.level.size() > kMostLines) return;
    }
  }

 private:
  Lines& out_;
};

std::vector<Corner> cornersOf(const Lines& all, bool right, bool top) {
  std::vector<Corner> out;
  for (const Line& v : all.upright) {
    for (const Line& h : all.level) {
      double down = top ? v.from - h.at : h.at - v.to, side = right ? h.from - v.at : v.at - h.to;
      if (down < -kSame || side < -kSame || down > kFarthest || side > kFarthest || std::fabs(down - side) > kUneven) continue;
      out.push_back({v.at, h.at, (down + side) / 2});
    }
  }
  return out;
}
}

bool cropMarksOf(QPDFPageObjectHelper& ph, std::array<double, 4>& trim, std::array<double, 4>& bleed) {
  Lines all;
  LineFinder finder(all);
  QPDFObjectHandle page = ph.getObjectHandle();
  finder.run(page.getKey("/Contents"), ph.getAttribute("/Resources", false), Mat(), 0);
  QPDFObjectHandle annots = page.getKey("/Annots");
  for (int i = 0; annots.isArray() && i < annots.getArrayNItems(); ++i) {
    QPDFObjectHandle a = annots.getArrayItem(i);
    if (!a.isDictionary() || !nameIs(a.getKey("/Subtype"), "/PrinterMark")) continue;
    QPDFObjectHandle ap = a.getKey("/AP"), look = ap.isDictionary() ? ap.getKey("/N") : ap, rect = a.getKey("/Rect");
    if (!look.isStream() || !rect.isArray() || rect.getArrayNItems() != 4) continue;
    QPDFObjectHandle box = look.getDict().getKey("/BBox");
    if (!box.isArray() || box.getArrayNItems() != 4) continue;
    Mat m = matrixOf(look.getDict().getKey("/Matrix"));
    m.e += numOf(rect.getArrayItem(0), 0) - (m.a * numOf(box.getArrayItem(0), 0) + m.c * numOf(box.getArrayItem(1), 0) + m.e);
    m.f += numOf(rect.getArrayItem(1), 0) - (m.b * numOf(box.getArrayItem(0), 0) + m.d * numOf(box.getArrayItem(1), 0) + m.f);
    finder.run(look, look.getDict().getKey("/Resources"), m, 0);
  }
  if (all.upright.size() < 4 || all.level.size() < 4) return false;
  struct Frame {
    std::array<double, 4> r;
    double gap = 0;
    double area() const { return (r[2] - r[0]) * (r[3] - r[1]); }
  };
  std::vector<Frame> frames;
  const std::vector<Corner> ll = cornersOf(all, false, false), lr = cornersOf(all, true, false), ul = cornersOf(all, false, true), ur = cornersOf(all, true, true);
  auto near = [](double a, double b, double by) { return std::fabs(a - b) <= by; };
  for (const Corner& a : ll) {
    for (const Corner& b : lr) {
      if (!near(a.y, b.y, kSame) || !near(a.gap, b.gap, kUneven) || b.x - a.x < 18) continue;
      for (const Corner& c : ul) {
        if (!near(a.x, c.x, kSame) || !near(a.gap, c.gap, kUneven) || c.y - a.y < 18) continue;
        for (const Corner& d : ur) {
          if (!near(d.x, b.x, kSame) || !near(d.y, c.y, kSame) || !near(a.gap, d.gap, kUneven)) continue;
          frames.push_back({{a.x, a.y, b.x, c.y}, (a.gap + b.gap + c.gap + d.gap) / 4});
        }
      }
      if (frames.size() > 5000) break;
    }
  }
  if (frames.empty()) return false;
  const Frame outer = *std::max_element(frames.begin(), frames.end(), [](const Frame& a, const Frame& b) { return a.area() < b.area(); });
  const Frame* inner = nullptr;
  for (const Frame& f : frames) {
    double by = f.r[0] - outer.r[0];
    if (by < 1 || by > kFarthest) continue;
    if (!near(f.r[1] - outer.r[1], by, 1) || !near(outer.r[2] - f.r[2], by, 1) || !near(outer.r[3] - f.r[3], by, 1)) continue;
    if (!inner || f.area() > inner->area()) inner = &f;
  }
  trim = inner ? inner->r : outer.r;
  bleed = outer.r;
  if (!inner && outer.gap > 0) bleed = {outer.r[0] - outer.gap, outer.r[1] - outer.gap, outer.r[2] + outer.gap, outer.r[3] + outer.gap};
  return true;
}
}
