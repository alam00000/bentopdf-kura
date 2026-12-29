#include <qpdf/QPDF.hh>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "passes.hh"
#include "util.hh"

namespace pdfa {
namespace {
using Obj = QPDFObjectHandle;

struct Point {
  double x, y;
};

std::vector<Point> pointsOf(Obj a) {
  std::vector<Point> out;
  for (int i = 0; a.isArray() && i + 1 < a.getArrayNItems(); i += 2) out.push_back({numOf(a.getArrayItem(i), 0), numOf(a.getArrayItem(i + 1), 0)});
  return out;
}

std::string n(double v) { return fmtFixed(v, 3) + " "; }
std::string at(Point p) { return n(p.x) + n(p.y); }

std::string colour(Obj c, bool stroke) {
  int k = c.isArray() ? c.getArrayNItems() : 0;
  if (k != 1 && k != 3 && k != 4) return "";
  std::string s;
  for (int i = 0; i < k; ++i) s += n(numOf(c.getArrayItem(i), 0));
  return s + (k == 1 ? (stroke ? "G " : "g ") : k == 3 ? (stroke ? "RG " : "rg ") : (stroke ? "K " : "k "));
}

std::string path(const std::vector<Point>& p, bool close) {
  std::string s;
  for (size_t i = 0; i < p.size(); ++i) s += at(p[i]) + (i ? "l " : "m ");
  return close ? s + "h " : s;
}

std::string oval(double x0, double y0, double x1, double y1) {
  double cx = (x0 + x1) / 2, cy = (y0 + y1) / 2, rx = (x1 - x0) / 2, ry = (y1 - y0) / 2, k = 0.5522847498;
  return at({x1, cy}) + "m " + at({x1, cy + ry * k}) + at({cx + rx * k, y1}) + at({cx, y1}) + "c " + at({cx - rx * k, y1}) +
         at({x0, cy + ry * k}) + at({x0, cy}) + "c " + at({x0, cy - ry * k}) + at({cx - rx * k, y0}) + at({cx, y0}) + "c " +
         at({cx + rx * k, y0}) + at({x1, cy - ry * k}) + at({x1, cy}) + "c h ";
}

struct Reach {
  double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
  void add(Point p, double r) {
    x0 = std::min(x0, p.x - r);
    y0 = std::min(y0, p.y - r);
    x1 = std::max(x1, p.x + r);
    y1 = std::max(y1, p.y + r);
  }
};

std::string lineEnd(const std::string& kind, Point tip, Point from, double w, bool filled) {
  double dx = tip.x - from.x, dy = tip.y - from.y, len = std::hypot(dx, dy);
  if (len < 1e-6 || kind.empty() || kind == "/None") return "";
  dx /= len;
  dy /= len;
  double r = 3 * w;
  auto place = [&](double along, double across) { return Point{tip.x + dx * along - dy * across, tip.y + dy * along + dx * across}; };
  const char* paint = filled ? "B " : "S ";
  double a = 9 * w * std::cos(M_PI / 6), b = 9 * w * std::sin(M_PI / 6);
  if (kind == "/OpenArrow") return path({place(-a, b), tip, place(-a, -b)}, false) + "S ";
  if (kind == "/ClosedArrow") return path({place(-a, b), tip, place(-a, -b)}, true) + paint;
  if (kind == "/ROpenArrow") return path({place(a, b), tip, place(a, -b)}, false) + "S ";
  if (kind == "/RClosedArrow") return path({place(a, b), tip, place(a, -b)}, true) + paint;
  if (kind == "/Butt") return path({place(0, r), place(0, -r)}, false) + "S ";
  if (kind == "/Slash") return path({place(b, a), place(-b, -a)}, false) + "S ";
  if (kind == "/Square") return path({place(-r, -r), place(r, -r), place(r, r), place(-r, r)}, true) + paint;
  if (kind == "/Diamond") return path({place(-r, 0), place(0, -r), place(r, 0), place(0, r)}, true) + paint;
  if (kind == "/Circle") return oval(tip.x - r, tip.y - r, tip.x + r, tip.y + r) + paint;
  return "";
}
}

bool drawAnnotLook(Ctx& ctx, Obj a) {
  std::string kind = nameOf(a.getKey("/Subtype"));
  Obj rect = a.getKey("/Rect");
  if (!rect.isArray() || rect.getArrayNItems() != 4) return false;
  std::vector<Point> corner = pointsOf(rect);
  double x0 = std::min(corner[0].x, corner[1].x), x1 = std::max(corner[0].x, corner[1].x);
  double y0 = std::min(corner[0].y, corner[1].y), y1 = std::max(corner[0].y, corner[1].y);

  Obj bs = a.getKey("/BS"), border = a.getKey("/Border");
  if (nameIs(a.getKey("/BE").isDictionary() ? a.getKey("/BE").getKey("/S") : Obj::newNull(), "/C")) return false;
  double w = 1;
  Obj dash;
  if (bs.isDictionary()) {
    w = numOf(bs.getKey("/W"), 1);
    if (nameIs(bs.getKey("/S"), "/D")) dash = bs.getKey("/D").isArray() ? bs.getKey("/D") : Obj::parse("[3]");
  } else if (border.isArray() && border.getArrayNItems() >= 3) {
    w = numOf(border.getArrayItem(2), 1);
    if (border.getArrayNItems() > 3 && border.getArrayItem(3).isArray()) dash = border.getArrayItem(3);
  }
  std::string line = colour(a.getKey("/C"), true), inside = colour(a.getKey("/IC"), false), body;
  bool stroked = w > 0 && !line.empty(), filled = !inside.empty();
  std::string set = line + inside + n(w) + "w ";
  double sum = 0;
  for (int i = 0; dash.isArray() && i < dash.getArrayNItems(); ++i) sum += numOf(dash.getArrayItem(i), 0);
  if (sum > 0) set += dash.unparse() + " 0 d ";
  const char* paint = filled && stroked ? "B " : filled ? "f " : "S ";
  Reach reach;
  bool multiply = false;

  if (kind == "/Square" || kind == "/Circle") {
    Obj rd = a.getKey("/RD");
    double d[4] = {0, 0, 0, 0};
    for (int i = 0; rd.isArray() && rd.getArrayNItems() == 4 && i < 4; ++i) d[i] = numOf(rd.getArrayItem(i), 0);
    double h = stroked ? w / 2 : 0, l = x0 + d[0] + h, b = y0 + d[1] + h, r = x1 - d[2] - h, t = y1 - d[3] - h;
    if (r <= l || t <= b) return false;
    if (stroked || filled) body = (kind == "/Square" ? n(l) + n(b) + n(r - l) + n(t - b) + "re " : oval(l, b, r, t)) + paint;
    reach.add({x0, y0}, 0);
    reach.add({x1, y1}, 0);
  } else if (kind == "/Line" || kind == "/PolyLine" || kind == "/Polygon") {
    std::vector<Point> p = pointsOf(a.getKey(kind == "/Line" ? "/L" : "/Vertices"));
    if (p.size() < 2 || a.hasKey("/Path") || numOf(a.getKey("/LL"), 0) != 0 || (a.getKey("/Cap").isBool() && a.getKey("/Cap").getBoolValue())) return false;
    bool closed = kind == "/Polygon";
    if (closed) {
      if (stroked || filled) body = path(p, true) + paint;
    } else if (stroked) {
      body = path(p, false) + "S ";
      Obj le = a.getKey("/LE");
      if (le.isArray() && le.getArrayNItems() == 2) {
        std::string ends = lineEnd(nameOf(le.getArrayItem(0)), p[0], p[1], w, filled) +
                           lineEnd(nameOf(le.getArrayItem(1)), p.back(), p[p.size() - 2], w, filled);
        if (!ends.empty()) body += "[] 0 d " + ends;
      }
    }
    for (Point q : p) reach.add(q, closed ? 5 * w : 10 * w);
  } else if (kind == "/Ink") {
    Obj ink = a.getKey("/InkList");
    set += "1 J 1 j ";
    for (int i = 0; ink.isArray() && i < ink.getArrayNItems(); ++i) {
      std::vector<Point> p = pointsOf(ink.getArrayItem(i));
      if (p.empty()) continue;
      if (p.size() == 1) p.push_back(p[0]);
      if (stroked) body += path(p, false) + "S ";
      for (Point q : p) reach.add(q, w);
    }
    if (reach.x0 > reach.x1) return false;
  } else if (kind == "/Highlight" || kind == "/Underline" || kind == "/StrikeOut" || kind == "/Squiggly") {
    std::vector<Point> q = pointsOf(a.getKey("/QuadPoints"));
    if (q.size() < 4) q = {{x0, y1}, {x1, y1}, {x0, y0}, {x1, y0}};
    std::string mark = colour(a.getKey("/C"), kind != "/Highlight");
    if (mark.empty()) mark = kind == "/Highlight" ? "1 1 0 rg " : "0 G ";
    multiply = kind == "/Highlight";
    for (size_t i = 0; i + 3 < q.size(); i += 4) {
      Point tl = q[i], tr = q[i + 1], bl = q[i + 2], br = q[i + 3];
      double tall = std::hypot(tl.x - bl.x, tl.y - bl.y), thick = std::max(0.3, tall / 14);
      if (tall < 1e-6) return false;
      auto up = [&](Point low, Point high, double by) { return Point{low.x + (high.x - low.x) * by, low.y + (high.y - low.y) * by}; };
      body += n(thick) + "w ";
      if (kind == "/Highlight") {
        body += path({tl, tr, br, bl}, true) + "f ";
      } else if (kind == "/Squiggly") {
        double wide = std::hypot(br.x - bl.x, br.y - bl.y);
        int steps = std::max(2, std::min(2000, static_cast<int>(wide / (2 * thick))));
        std::vector<Point> wave;
        for (int s = 0; s <= steps; ++s) {
          double along = static_cast<double>(s) / steps, high = (s % 2 ? 3 : 1) * thick / tall;
          wave.push_back({bl.x + (br.x - bl.x) * along + (tl.x - bl.x) * high, bl.y + (br.y - bl.y) * along + (tl.y - bl.y) * high});
        }
        body += path(wave, false) + "S ";
      } else {
        double by = kind == "/StrikeOut" ? 0.45 : thick / tall;
        body += path({up(bl, tl, by), up(br, tr, by)}, false) + "S ";
      }
      for (Point c : {tl, tr, bl, br}) reach.add(c, thick);
    }
    set = mark;
  } else if (kind == "/Link") {
    w = std::min(w, std::min(x1 - x0, y1 - y0) / 2);
    if ((!bs.isDictionary() && !border.isArray()) || w <= 0 || !(static_cast<long long>(numOf(a.getKey("/F"), 0)) & 4)) return false;
    if (line.empty()) set = "0 G " + set;
    set += n(w) + "w ";
    bool under = bs.isDictionary() && nameIs(bs.getKey("/S"), "/U");
    body = under ? path({{x0, y0 + w / 2}, {x1, y0 + w / 2}}, false) + "S "
                 : n(x0 + w / 2) + n(y0 + w / 2) + n(x1 - x0 - w) + n(y1 - y0 - w) + "re S ";
    reach.add({x0, y0}, 0);
    reach.add({x1, y1}, 0);
  } else {
    return false;
  }

  Obj form = Obj::newStream(&ctx.pdf);
  Obj d = form.getDict();
  Obj box = Obj::parse("[" + n(reach.x0) + n(reach.y0) + n(reach.x1) + n(reach.y1) + "]");
  d.replaceKey("/Type", Obj::newName("/XObject"));
  d.replaceKey("/Subtype", Obj::newName("/Form"));
  d.replaceKey("/BBox", box);
  double see = numOf(a.getKey("/CA"), 1);
  if ((multiply || see < 1) && !body.empty()) {
    d.replaceKey("/Resources", Obj::parse("<< /ExtGState << /Look << /Type /ExtGState /CA " + fmtFixed(see, 3) + " /ca " + fmtFixed(see, 3) +
                                          (multiply ? " /BM /Multiply" : "") + " >> >> >>"));
    set = "/Look gs " + set;
  }
  form.replaceStreamData(body.empty() ? std::string(" ") : "q " + set + body + "Q", Obj::newNull(), Obj::newNull());
  Obj ap = Obj::newDictionary();
  ap.replaceKey("/N", ctx.pdf.makeIndirectObject(form));
  a.replaceKey("/AP", ap);
  a.replaceKey("/Rect", box);
  return true;
}
}
