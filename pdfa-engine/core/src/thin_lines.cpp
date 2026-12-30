#include <qpdf/Pl_Buffer.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageObjectHelper.hh>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "content_ops.hh"
#include "fixup.hh"

namespace pdfa {
namespace {
using Obj = QPDFObjectHandle;
struct Pt {
  double x = 0, y = 0;
};

Pt at(const Mat& m, Pt p) { return {m.a * p.x + m.c * p.y + m.e, m.b * p.x + m.d * p.y + m.f}; }
double detOf(const Mat& m) { return m.a * m.d - m.b * m.c; }
double lengthOf(const Mat& m, double x, double y) { return std::hypot(m.a * x + m.c * y, m.b * x + m.d * y); }

struct SubPath {
  size_t start = 0, end = 0;
  std::vector<Pt> pts;
  bool curved = false;
};

struct Rewritten {
  bool changed = false;
  std::string data;
  Obj res;
};

class ThinLines {
 public:
  ThinLines(double limit, double upTo, bool fills, bool patterns, bool type3)
      : limit_(limit), upTo_(upTo), fills_(fills), patterns_(patterns), type3_(type3) {}
  int count = 0;

  Rewritten rewrite(Obj contents, Obj res, const Mat& base, double lineWidth, int depth) {
    Rewritten out;
    out.res = res;
    ContentOps list;
    try {
      Pl_Buffer buf("thin");
      std::string all;
      contents.pipeContentStreams(&buf, "thin", all);
      buf.finish();
      out.data = buf.getString();
      Obj::parseContentStream(contents, &list);
    } catch (...) {
      return out;
    }
    Pass p{base, lineWidth, depth};
    p.out = &out;
    if (patterns_) tiles(p);
    for (const ContentOp& o : list.ops) step(p, o);
    if (p.edits.empty()) return out;
    std::string made;
    size_t from = 0;
    std::stable_sort(p.edits.begin(), p.edits.end(), [](const Edit& a, const Edit& b) { return a.start < b.start; });
    for (const Edit& e : p.edits) {
      if (e.start < from || e.end > out.data.size()) continue;
      made.append(out.data, from, e.start - from);
      made += e.text;
      from = e.end;
    }
    made.append(out.data, from, std::string::npos);
    out.data = std::move(made);
    out.changed = true;
    return out;
  }

  void letters() {
    for (auto& f : fonts_) {
      Obj font = f.second.first;
      Obj procs = font.getKey("/CharProcs");
      for (const std::string& k : procs.isDictionary() ? procs.getKeys() : std::set<std::string>()) {
        Obj proc = procs.getKey(k);
        if (!proc.isStream()) continue;
        Rewritten r = rewrite(proc, font.getKey("/Resources"), f.second.second, 1, 1);
        if (!r.changed) continue;
        proc.replaceStreamData(r.data, Obj::newNull(), Obj::newNull());
        if (r.res.isDictionary()) font.replaceKey("/Resources", r.res);
      }
    }
  }

 private:
  struct Edit {
    size_t start, end;
    std::string text;
  };
  struct State {
    Mat ctm;
    double width = 1, written = 1;
    int render = 0;
    Obj font;
    double size = 0, stretch = 1;
  };
  struct Pass {
    Pass(const Mat& b, double w, int d) : base(b), depth(d) {
      s.ctm = b;
      s.width = s.written = w;
    }
    Mat base;
    int depth;
    State s;
    std::vector<State> saved;
    Mat text;
    std::vector<SubPath> path;
    bool clips = false, untidy = false;
    std::vector<Edit> edits;
    Rewritten* out = nullptr;
    std::set<std::string> owned;
  };

  Obj ownedDict(Pass& p, const char* key) {
    if (p.owned.insert("").second) p.out->res = p.out->res.isDictionary() ? p.out->res.shallowCopy() : Obj::newDictionary();
    if (p.owned.insert(key).second) {
      Obj d = p.out->res.getKey(key);
      p.out->res.replaceKey(key, d.isDictionary() ? d.shallowCopy() : Obj::newDictionary());
    }
    return p.out->res.getKey(key);
  }

  Obj resource(const Pass& p, const char* kind, const std::string& name) {
    Obj d = p.out->res.isDictionary() ? p.out->res.getKey(kind) : Obj::newNull();
    return d.isDictionary() ? d.getKey(name) : Obj::newNull();
  }

  Obj scaled(Obj stream, const Mat& base, double width, int depth) {
    if (depth > 16 || std::fabs(detOf(base)) < 1e-12) return stream;
    auto near = [](double v) { return std::lround(v * 1000); };
    auto key = std::make_tuple(stream.getObjGen(), near(base.a), near(base.b), near(base.c), near(base.d), near(width));
    auto known = made_.find(key);
    if (known != made_.end()) return known->second;
    made_[key] = stream;
    Obj d = stream.getDict();
    Rewritten r = rewrite(stream, d.getKey("/Resources"), base, width, depth);
    if (!r.changed && !r.res.isDictionary()) return stream;
    if (!r.changed && r.res.isSameObjectAs(d.getKey("/Resources"))) return stream;
    Obj copy = stream.copyStream();
    copy.replaceStreamData(r.data, Obj::newNull(), Obj::newNull());
    if (r.res.isDictionary()) copy.getDict().replaceKey("/Resources", r.res);
    made_[key] = copy;
    return copy;
  }

  void tiles(Pass& p) {
    Obj d = p.out->res.isDictionary() ? p.out->res.getKey("/Pattern") : Obj::newNull();
    for (const std::string& k : d.isDictionary() ? d.getKeys() : std::set<std::string>()) {
      Obj t = d.getKey(k);
      if (!t.isStream()) continue;
      Obj now = scaled(t, mul(matrixOf(t.getDict().getKey("/Matrix")), p.base), 1, p.depth + 1);
      if (!now.isSameObjectAs(t)) ownedDict(p, "/Pattern").replaceKey(k, now);
    }
  }

  void useWidth(Pass& p, double width, size_t where) {
    if (std::fabs(p.s.written - width) < 1e-6) return;
    if (std::fabs(width - p.s.width) > 1e-6) ++count;
    p.edits.push_back({where, where, " " + fmtFixed(width, 5) + " w\n"});
    p.s.written = width;
  }

  void stroke(Pass& p, const ContentOp& o) {
    double det = std::fabs(detOf(p.s.ctm)), most = 0;
    if (det < 1e-12 || p.path.empty()) return;
    for (const SubPath& sp : p.path) {
      for (size_t i = 0; i + 1 < sp.pts.size(); ++i) {
        double x = sp.pts[i + 1].x - sp.pts[i].x, y = sp.pts[i + 1].y - sp.pts[i].y, l = std::hypot(x, y);
        if (l > 1e-9) most = std::max(most, lengthOf(p.s.ctm, x / l, y / l));
      }
    }
    if (most <= 0) most = std::sqrt(det);
    bool thin = tooThin(p.s.width * det / most);
    useWidth(p, thin ? limit_ * most / det : p.s.width, p.untidy ? o.start : p.path.front().start);
  }

  void fill(Pass& p) {
    double det = detOf(p.s.ctm);
    if (!fills_ || p.clips || p.untidy || std::fabs(det) < 1e-12) return;
    for (const SubPath& sp : p.path) {
      if (sp.curved) continue;
      std::vector<Pt> q;
      for (Pt v : sp.pts) {
        Pt w = at(p.s.ctm, v);
        if (q.empty() || std::hypot(w.x - q.back().x, w.y - q.back().y) > 1e-6) q.push_back(w);
      }
      if (q.size() > 1 && std::hypot(q[0].x - q.back().x, q[0].y - q.back().y) < 1e-6) q.pop_back();
      if (q.size() < 2) continue;
      Pt a = q[0], b = q[1];
      double longest = 0, area = 0;
      for (size_t i = 0; i < q.size(); ++i) {
        for (size_t j = i + 1; j < q.size() && q.size() <= 8; ++j) {
          double l = std::hypot(q[j].x - q[i].x, q[j].y - q[i].y);
          if (l > longest) longest = l, a = q[i], b = q[j];
        }
        const Pt& n = q[(i + 1) % q.size()];
        area += (q[i].x * n.y - n.x * q[i].y) / 2;
      }
      bool flat = q.size() <= 8 && longest > 0 && std::fabs(area) / longest < 1e-4;
      if (!flat) {
        if (q.size() != 4) continue;
        double ex = q[1].x - q[0].x, ey = q[1].y - q[0].y, fx = q[2].x - q[1].x, fy = q[2].y - q[1].y;
        double e = std::hypot(ex, ey), f = std::hypot(fx, fy);
        if (std::hypot(q[2].x - q[3].x - ex, q[2].y - q[3].y - ey) > 0.01 * std::max(e, f)) continue;
        Pt m{(q[0].x + q[2].x) / 2, (q[0].y + q[2].y) / 2};
        double ux = e >= f ? ex : fx, uy = e >= f ? ey : fy;
        a = {m.x - ux / 2, m.y - uy / 2};
        b = {m.x + ux / 2, m.y + uy / 2};
        longest = std::max(e, f);
        if (!tooThin(std::fabs(area) / longest)) continue;
      }
      if (longest < 2 * limit_) continue;
      double side = (area < 0 ? -1 : 1) * limit_ / 2 / longest;
      double nx = -(b.y - a.y) * side, ny = (b.x - a.x) * side;
      Pt c[4] = {{a.x - nx, a.y - ny}, {b.x - nx, b.y - ny}, {b.x + nx, b.y + ny}, {a.x + nx, a.y + ny}};
      std::string text;
      for (int i = 0; i < 4; ++i) {
        double x = c[i].x - p.s.ctm.e, y = c[i].y - p.s.ctm.f;
        text += fmtFixed((x * p.s.ctm.d - y * p.s.ctm.c) / det, 5) + " " + fmtFixed((y * p.s.ctm.a - x * p.s.ctm.b) / det, 5) +
                (i == 0 ? " m\n" : " l\n");
      }
      p.edits.push_back({sp.start, sp.end, text + "h"});
      ++count;
    }
  }

  void show(Pass& p, const ContentOp& o) {
    double iso = std::sqrt(std::fabs(detOf(p.s.ctm)));
    int r = p.s.render & 3;
    if (iso > 1e-6 && (r == 1 || r == 2)) useWidth(p, tooThin(p.s.width * iso) ? limit_ / iso : p.s.width, o.start);
    if (!type3_ || !p.s.font.isDictionary() || !nameIs(p.s.font.getKey("/Subtype"), "/Type3")) return;
    Mat size;
    size.a = p.s.size * p.s.stretch;
    size.d = p.s.size;
    Mat m = mul(mul(mul(matrixOf(p.s.font.getKey("/FontMatrix")), size), p.text), p.s.ctm);
    if (std::fabs(detOf(m)) < 1e-15) return;
    auto it = fonts_.find(p.s.font.getObjGen());
    if (it == fonts_.end()) fonts_.emplace(p.s.font.getObjGen(), std::make_pair(p.s.font, m));
    else if (std::fabs(detOf(m)) < std::fabs(detOf(it->second.second))) it->second.second = m;
  }

  void step(Pass& p, const ContentOp& o) {
    const std::string& op = o.op;
    const std::vector<double>& n = o.n;
    auto begin = [&](Pt v) {
      p.path.emplace_back();
      p.path.back().start = o.start;
      p.path.back().pts.push_back(v);
    };
    auto extend = [&](Pt v) {
      if (p.path.empty()) begin(v);
      else p.path.back().pts.push_back(v);
    };
    static const std::set<std::string> build = {"m", "l", "c", "v", "y", "h", "re"};
    static const std::set<std::string> paint = {"S", "s", "f", "F", "f*", "B", "B*", "b", "b*", "n"};
    if (build.count(op)) {
      if (op == "m" && n.size() >= 2) begin({n[0], n[1]});
      if (op == "l" && n.size() >= 2) extend({n[0], n[1]});
      if ((op == "c" && n.size() >= 6) || ((op == "v" || op == "y") && n.size() >= 4)) {
        for (size_t i = 0; i + 1 < n.size(); i += 2) extend({n[i], n[i + 1]});
        p.path.back().curved = true;
      }
      if (op == "h" && !p.path.empty()) p.path.back().pts.push_back(p.path.back().pts.front());
      if (op == "re" && n.size() >= 4) {
        begin({n[0], n[1]});
        for (Pt v : {Pt{n[0] + n[2], n[1]}, Pt{n[0] + n[2], n[1] + n[3]}, Pt{n[0], n[1] + n[3]}, Pt{n[0], n[1]}}) extend(v);
      }
      if (!p.path.empty()) p.path.back().end = o.end;
      return;
    }
    if (op == "W" || op == "W*") {
      p.clips = true;
      return;
    }
    if (paint.count(op)) {
      if (op != "n" && op != "f" && op != "F" && op != "f*") {
        if (op[0] == 's' || op[0] == 'b') {
          if (!p.path.empty()) p.path.back().pts.push_back(p.path.back().pts.front());
        }
        stroke(p, o);
      } else if (op != "n") {
        fill(p);
      }
      p.path.clear();
      p.clips = p.untidy = false;
      return;
    }
    if (!p.path.empty()) p.untidy = true;
    if (op == "q") {
      if (p.saved.size() < 512) p.saved.push_back(p.s);
    } else if (op == "Q") {
      if (!p.saved.empty()) {
        p.s = p.saved.back();
        p.saved.pop_back();
      }
    } else if (op == "cm" && n.size() >= 6) {
      Mat m;
      m.a = n[0]; m.b = n[1]; m.c = n[2]; m.d = n[3]; m.e = n[4]; m.f = n[5];
      p.s.ctm = mul(m, p.s.ctm);
    } else if (op == "w" && !n.empty()) {
      p.s.width = p.s.written = std::fabs(n[0]);
    } else if (op == "gs") {
      Obj g = resource(p, "/ExtGState", o.name);
      if (g.isDictionary() && g.getKey("/LW").isNumber()) p.s.width = p.s.written = std::fabs(g.getKey("/LW").getNumericValue());
    } else if (op == "BT") {
      p.text = Mat();
    } else if (op == "Tm" && n.size() >= 6) {
      p.text.a = n[0]; p.text.b = n[1]; p.text.c = n[2]; p.text.d = n[3];
    } else if (op == "Tr" && !n.empty()) {
      p.s.render = static_cast<int>(n[0]);
    } else if (op == "Tz" && !n.empty()) {
      p.s.stretch = n[0] / 100;
    } else if (op == "Tf" && !n.empty()) {
      p.s.font = resource(p, "/Font", o.name);
      p.s.size = n.back();
    } else if (op == "Tj" || op == "TJ" || op == "'" || op == "\"") {
      show(p, o);
    } else if (op == "Do") {
      Obj x = resource(p, "/XObject", o.name);
      if (!x.isStream() || !nameIs(x.getDict().getKey("/Subtype"), "/Form")) return;
      useWidth(p, p.s.width, o.start);
      Obj now = scaled(x, mul(matrixOf(x.getDict().getKey("/Matrix")), p.s.ctm), p.s.width, p.depth + 1);
      if (now.isSameObjectAs(x)) return;
      Obj xs = ownedDict(p, "/XObject");
      std::string name;
      for (int i = 0; name.empty() || (xs.hasKey(name) && !xs.getKey(name).isSameObjectAs(now)); ++i) name = "/KT" + std::to_string(i);
      xs.replaceKey(name, now);
      p.edits.push_back({o.start, o.end, name + " Do"});
    }
  }

  bool tooThin(double w) const { return w < limit_ * 0.999 && (upTo_ <= 0 || w <= upTo_ * 1.001); }

  double limit_, upTo_;
  bool fills_, patterns_, type3_;
  std::map<std::tuple<QPDFObjGen, long, long, long, long, long>, Obj> made_;
  std::map<QPDFObjGen, std::pair<Obj, Mat>> fonts_;
};
}

bool fixThinLines(const FixupCtx& f) {
  double limit = f.num("width");
  if (limit <= 0) return true;
  ThinLines t(limit, f.num("up_to"), f.flag("fills"), f.flag("patterns"), f.flag("type3"));
  for (auto& ph : f.pages) {
    Obj page = ph.getObjectHandle(), contents = page.getKey("/Contents"), res = ph.getAttribute("/Resources", false);
    if (!contents.isStream() && !contents.isArray()) continue;
    Mat base;
    base.a = base.d = page.getKey("/UserUnit").isNumber() ? page.getKey("/UserUnit").getNumericValue() : 1;
    Rewritten r = t.rewrite(contents, res, base, 1, 0);
    if (r.changed) page.replaceKey("/Contents", f.ctx.pdf.makeIndirectObject(Obj::newStream(&f.ctx.pdf, r.data)));
    if (r.res.isDictionary() && !r.res.isSameObjectAs(res)) page.replaceKey("/Resources", r.res);
  }
  t.letters();
  if (t.count) f.note(std::to_string(t.count) + " thin line(s) drawn " + fmtFixed(limit, 3) + " pt wide");
  else f.fail("no thinner lines");
  return true;
}
}
