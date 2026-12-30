#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/QPDFWriter.hh>

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "colorconv.hh"
#include "content_ops.hh"
#include "ctx.hh"
#include "encodings.hh"
#include "fonts_ft.hh"
#include "images.hh"
#include "passes.hh"
#include "pdffunc.hh"
#include "profile_types.hh"
#include "profile_vars.hh"
#include "textextract.hh"
#include "util.hh"

namespace pdfa {
namespace {
using Obj = QPDFObjectHandle;

constexpr int kColumns = 10;
constexpr int kRows = 4;
constexpr double kCell = 40;
constexpr double kEndless = 14400;
constexpr double kPicture = 200;
constexpr size_t kMostCodes = 2000;
constexpr int kDeepest = 28;

std::string latinSafe(const std::string& s) {
  if (validUtf8(s)) return s;
  std::string o;
  for (unsigned char c : s) o += utf8Of(c);
  return o;
}

Json text(const std::string& s) {
  Json j;
  j.type = Json::kStr;
  j.str = latinSafe(s);
  return j;
}

Json number(double v) {
  Json j;
  j.type = Json::kNum;
  j.num = std::isfinite(v) ? v : 0;
  return j;
}

Json flag(bool v) {
  Json j;
  j.type = Json::kBool;
  j.b = v;
  return j;
}

Json list() {
  Json j;
  j.type = Json::kArr;
  return j;
}

Json record() {
  Json j;
  j.type = Json::kObj;
  return j;
}

void put(Json& to, const char* key, Json v) { to.obj.emplace_back(key, std::move(v)); }

void putName(Json& to, const char* key, Obj v) {
  if (v.isName()) put(to, key, text(v.getName().substr(1)));
}

void putNumber(Json& to, const char* key, Obj v) {
  if (v.isNumber()) put(to, key, number(v.getNumericValue()));
}

void putNumbers(Json& to, const char* key, Obj v) {
  if (!v.isArray() || v.getArrayNItems() > 64) return;
  Json l = list();
  for (int i = 0; i < v.getArrayNItems(); ++i) {
    Obj n = v.getArrayItem(i);
    if (n.isNumber()) l.arr.push_back(number(n.getNumericValue()));
    else if (n.isBool()) l.arr.push_back(flag(n.getBoolValue()));
    else return;
  }
  put(to, key, l);
}

std::string dataOf(Obj stream) {
  try {
    auto b = stream.getStreamData(qpdf_dl_all);
    return std::string(reinterpret_cast<const char*>(b->getBuffer()), b->getSize());
  } catch (...) {
    return std::string();
  }
}

std::string rawOf(Obj stream) {
  try {
    auto b = stream.getRawStreamData();
    return std::string(reinterpret_cast<const char*>(b->getBuffer()), b->getSize());
  } catch (...) {
    return std::string();
  }
}

struct Bounds {
  double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
  void add(double x, double y) {
    x0 = std::min(x0, x);
    y0 = std::min(y0, y);
    x1 = std::max(x1, x);
    y1 = std::max(y1, y);
  }
  void add(const Mat& m, double x, double y) { add(m.a * x + m.c * y + m.e, m.b * x + m.d * y + m.f); }
  double w() const { return x1 - x0; }
  double h() const { return y1 - y0; }
  bool good() const {
    return std::isfinite(w()) && std::isfinite(h()) && w() > 1e-9 && h() > 1e-9 && w() < 1e12 && h() < 1e12;
  }
};

struct Item {
  std::string kind;
  Obj obj, res;
  std::set<int> pages;
  std::set<uint32_t> codes;
  int color = -1;
};

struct Found {
  std::set<int> items;
  bool usesFill = false, usesStroke = false;
};

class Collector {
 public:
  std::vector<Item> items;
  std::map<std::string, std::string> signs;

  int add(const std::string& kind, const std::string& key, Obj obj, Obj res) {
    auto hit = index_.find(kind + key);
    if (hit != index_.end()) return hit->second;
    int id = static_cast<int>(items.size());
    index_[kind + key] = id;
    Item it;
    it.kind = kind;
    it.obj = obj;
    it.res = res;
    items.push_back(it);
    return id;
  }

  std::string sign(Obj o, int depth = 0) {
    if (depth > 12) return "~";
    if (o.isIndirect()) {
      auto hit = signed_.find(o.getObjGen());
      if (hit != signed_.end()) return hit->second;
      signed_[o.getObjGen()] = "@" + o.getObjGen().unparse(',');
    }
    std::string s;
    if (o.isStream()) {
      std::string raw = depth || !nameIs(o.getDict().getKey("/Subtype"), "/Image") ? dataOf(o) : rawOf(o) + o.getDict().getKey("/Filter").unparse();
      s = "{" + std::to_string(raw.size()) + ":" + std::to_string(std::hash<std::string>()(raw)) + sign(o.getDict(), depth + 1) + "}";
    } else if (o.isArray()) {
      s = "[";
      for (int i = 0; i < o.getArrayNItems(); ++i) s += sign(o.getArrayItem(i), depth + 1) + " ";
      s += "]";
    } else if (o.isDictionary()) {
      s = "<";
      for (const std::string& k : o.getKeys()) {
        if (k != "/Length" && k != "/Filter" && k != "/DecodeParms" && k != "/Metadata") s += k + sign(o.getKey(k), depth + 1);
      }
      s += ">";
    } else {
      s = o.unparseResolved();
    }
    if (s.size() > 200) s = "#" + std::to_string(std::hash<std::string>()(s)) + "." + std::to_string(s.size());
    if (o.isIndirect()) signed_[o.getObjGen()] = s;
    return s;
  }

  int font(Obj f) {
    return add("font", sign(f), f, Obj());
  }

  int color(Obj cs, Obj res, int depth = 0) {
    if (depth > 8) return -1;
    if (cs.isName()) {
      std::string n = cs.getName();
      Obj named = res.isDictionary() ? res.getKey("/ColorSpace") : Obj();
      if (n == "/G") n = "/DeviceGray";
      if (n == "/RGB") n = "/DeviceRGB";
      if (n == "/CMYK") n = "/DeviceCMYK";
      if (n == "/DeviceGray" || n == "/DeviceRGB" || n == "/DeviceCMYK") return add("color", n, Obj::newName(n), Obj());
      if (n == "/Pattern" || !named.isDictionary() || !named.hasKey(n) || nameIs(named.getKey(n), n)) return -1;
      return color(named.getKey(n), res, depth + 1);
    }
    if (!cs.isArray() || cs.getArrayNItems() < 1) return -1;
    if (nameIs(cs.getArrayItem(0), "/Pattern")) return cs.getArrayNItems() > 1 ? color(cs.getArrayItem(1), res, depth + 1) : -1;
    if (cs.getArrayNItems() == 1) return color(cs.getArrayItem(0), Obj(), depth + 1);
    int id = add("color", sign(cs), cs, res);
    std::string fam = nameOf(cs.getArrayItem(0));
    if (fam == "/Indexed" || fam == "/I") {
      int base = color(cs.getArrayItem(1), res, depth + 1);
      items[static_cast<size_t>(id)].color = base;
    }
    return id;
  }

  Found scan(Obj content, Obj res, int depth);
  Found form(Obj stream, Obj res, const std::string& key, int depth) {
    if (depth > kDeepest) return Found();
    auto hit = done_.find(key);
    if (hit != done_.end()) return hit->second;
    done_[key] = Found();
    Obj own = stream.getDict().getKey("/Resources");
    Found f = scan(stream, own.isDictionary() ? own : res, depth + 1);
    done_[key] = f;
    return f;
  }
  std::string keyOf(Obj o) { return o.isIndirect() ? o.getObjGen().unparse(',') : sign(o); }

 private:
  std::map<std::string, int> index_;
  std::map<QPDFObjGen, std::string> signed_;
  std::map<std::string, Found> done_;
};

class Reader : public Obj::ParserCallbacks {
 public:
  Reader(Collector& to, Obj res, int depth, Found& found) : c_(to), res_(res), depth_(depth), found_(found) {}

  void handleObject(Obj o) override {
    if (o.isInlineImage()) return;
    if (!o.isOperator()) {
      if (args_.size() < 4096) args_.push_back(o);
      return;
    }
    run(o.getOperatorValue());
    args_.clear();
  }
  void handleEOF() override {}

 private:
  struct Paint {
    int color = -2;
    Obj pattern;
  };
  struct State {
    Paint fill, stroke;
    Obj font;
    int mode = 0;
  };

  Obj named(const char* kind) {
    Obj d = res_.isDictionary() ? res_.getKey(kind) : Obj();
    return d.isDictionary() && !args_.empty() && args_.back().isName() ? d.getKey(args_.back().getName()) : Obj();
  }

  void take(const Found& f) {
    found_.items.insert(f.items.begin(), f.items.end());
    if (f.usesFill) use(s_.fill, false);
    if (f.usesStroke) use(s_.stroke, true);
  }

  void have(int id) {
    if (id < 0) return;
    found_.items.insert(id);
    const Item& it = c_.items[static_cast<size_t>(id)];
    if (it.kind == "color" && it.color >= 0) found_.items.insert(it.color);
  }

  void shading(Obj sh) {
    Obj d = sh.isStream() ? sh.getDict() : sh;
    if (!d.isDictionary()) return;
    int id = c_.add("shading", c_.keyOf(sh), sh, res_);
    have(id);
    int color = c_.color(d.getKey("/ColorSpace"), res_);
    c_.items[id].color = color;
    have(color);
  }

  void use(Paint& p, bool stroke) {
    if (p.color == -2 && !p.pattern.isInitialized()) {
      (stroke ? found_.usesStroke : found_.usesFill) = true;
      return;
    }
    have(p.color);
    if (!p.pattern.isInitialized()) return;
    Obj pat = p.pattern;
    Obj d = pat.isStream() ? pat.getDict() : pat;
    if (!d.isDictionary()) return;
    if (numOf(d.getKey("/PatternType"), 0) == 2) {
      shading(d.getKey("/Shading"));
    } else if (pat.isStream()) {
      std::string key = c_.keyOf(pat);
      have(c_.add("pattern", key, pat, res_));
      Found f = c_.form(pat, res_, "p" + key, depth_);
      found_.items.insert(f.items.begin(), f.items.end());
    }
  }

  void paint(bool fill, bool stroke) {
    if (fill) use(s_.fill, false);
    if (stroke) use(s_.stroke, true);
  }

  void setColor(Paint& p, Obj cs) {
    p = Paint();
    p.color = c_.color(cs, res_);
  }

  void look() {
    Obj g = named("/ExtGState");
    if (!g.isDictionary()) return;
    Obj f = g.getKey("/Font");
    if (f.isArray() && f.getArrayNItems() == 2 && f.getArrayItem(0).isDictionary()) s_.font = f.getArrayItem(0);
    Obj mask = g.getKey("/SMask"), blend = g.getKey("/BM");
    if (blend.isArray() && blend.getArrayNItems()) blend = blend.getArrayItem(0);
    bool sees = numOf(g.getKey("/ca"), 1) < 1 || numOf(g.getKey("/CA"), 1) < 1 || mask.isDictionary() ||
                (blend.isName() && blend.getName() != "/Normal" && blend.getName() != "/Compatible");
    if (!sees) return;
    Obj facts = Obj::newDictionary();
    facts.replaceKey("/ca", Obj::newReal(numOf(g.getKey("/ca"), 1), 4));
    facts.replaceKey("/CA", Obj::newReal(numOf(g.getKey("/CA"), 1), 4));
    facts.replaceKey("/BM", blend.isName() ? blend : Obj::newName("/Normal"));
    if (mask.isDictionary()) facts.replaceKey("/S", mask.getKey("/S").isName() ? mask.getKey("/S") : Obj::newName("/Alpha"));
    have(c_.add("transparency", facts.unparse(), facts, Obj()));
    Obj group = mask.isDictionary() ? mask.getKey("/G") : Obj();
    if (group.isStream()) {
      have(c_.add("form", c_.keyOf(group), group, res_));
      Found in = c_.form(group, res_, "f" + c_.keyOf(group), depth_);
      found_.items.insert(in.items.begin(), in.items.end());
    }
  }

  void show() {
    if (!s_.font.isInitialized() || !s_.font.isDictionary()) return;
    int id = c_.font(s_.font);
    have(id);
    note(id);
    int m = s_.mode & 3;
    if (nameIs(s_.font.getKey("/Subtype"), "/Type3")) {
      m = 0;
      Obj procs = s_.font.getKey("/CharProcs");
      Obj own = s_.font.getKey("/Resources");
      for (const std::string& k : procs.isDictionary() ? procs.getKeys() : std::set<std::string>()) {
        Obj proc = procs.getKey(k);
        if (!proc.isStream()) continue;
        Found f = c_.form(proc, own.isDictionary() ? own : res_, "t" + c_.keyOf(proc), depth_);
        found_.items.insert(f.items.begin(), f.items.end());
      }
    }
    if (m != 3) paint(m == 0 || m == 2, m == 1 || m == 2);
  }

  void note(int id) {
    auto known = spaces_.find(id);
    if (known == spaces_.end()) {
      Split sp;
      Obj f = c_.items[id].obj;
      sp.wide = nameIs(f.getKey("/Subtype"), "/Type0");
      std::map<uint32_t, int> cids;
      if (sp.wide) loadEncodingCmap(f.getKey("/Encoding"), sp.spaces, cids);
      known = spaces_.emplace(id, sp).first;
    }
    const Split& sp = known->second;
    auto eat = [&](const std::string& v) {
      size_t i = 0;
      while (i < v.size()) {
        size_t len = sp.wide ? 2 : 1;
        if (!sp.spaces.empty()) len = static_cast<size_t>(sp.spaces.front().bytes);
        uint32_t code = 0;
        bool hit = false;
        for (size_t n = 1; n <= 4 && i + n <= v.size() && !hit; ++n) {
          code = (code << 8) | static_cast<unsigned char>(v[i + n - 1]);
          for (const CmapSpace& r : sp.spaces) hit = hit || (static_cast<size_t>(r.bytes) == n && code >= r.lo && code <= r.hi);
          if (hit) len = n;
        }
        if (i + len > v.size()) break;
        code = 0;
        for (size_t n = 0; n < len; ++n) code = (code << 8) | static_cast<unsigned char>(v[i + n]);
        c_.items[id].codes.insert(code | (sp.wide ? static_cast<uint32_t>(len == 1) << 31 : 0u));
        i += len;
      }
    };
    for (Obj& a : args_) {
      if (a.isString()) eat(a.getStringValue());
      for (int i = 0; a.isArray() && i < a.getArrayNItems(); ++i) {
        if (a.getArrayItem(i).isString()) eat(a.getArrayItem(i).getStringValue());
      }
    }
  }

  void draw() {
    Obj x = named("/XObject");
    if (!x.isStream()) return;
    Obj d = x.getDict();
    if (nameIs(d.getKey("/Subtype"), "/Form")) {
      std::string key = c_.keyOf(x);
      have(c_.add("form", key, x, res_));
      take(c_.form(x, res_, "f" + key, depth_));
      return;
    }
    if (!nameIs(d.getKey("/Subtype"), "/Image")) return;
    int id = c_.add("image", c_.sign(x), x, res_);
    have(id);
    if (d.getKey("/ImageMask").isBool() && d.getKey("/ImageMask").getBoolValue()) return use(s_.fill, false);
    int color = c_.color(d.getKey("/ColorSpace"), res_);
    c_.items[id].color = color;
    have(color);
  }

  void run(const std::string& op) {
    static const std::map<std::string, int> paints = {{"f", 1}, {"F", 1}, {"f*", 1}, {"S", 2}, {"s", 2},
                                                      {"B", 3}, {"B*", 3}, {"b", 3}, {"b*", 3}};
    static const std::map<std::string, const char*> device = {
        {"g", "/DeviceGray"}, {"rg", "/DeviceRGB"}, {"k", "/DeviceCMYK"},
        {"G", "/DeviceGray"}, {"RG", "/DeviceRGB"}, {"K", "/DeviceCMYK"}};
    auto p = paints.find(op);
    auto d = device.find(op);
    if (p != paints.end()) {
      paint(p->second & 1, p->second & 2);
    } else if (d != device.end()) {
      setColor(op[0] < 'a' ? s_.stroke : s_.fill, Obj::newName(d->second));
    } else if (op == "q") {
      if (stack_.size() < 4096) stack_.push_back(s_);
      else ++over_;
    } else if (op == "Q") {
      if (over_) {
        --over_;
      } else if (!stack_.empty()) {
        s_ = stack_.back();
        stack_.pop_back();
      }
    } else if ((op == "cs" || op == "CS") && !args_.empty()) {
      setColor(op == "CS" ? s_.stroke : s_.fill, args_.back());
    } else if (op == "scn" || op == "SCN") {
      if (!args_.empty() && args_.back().isName()) {
        Obj pat = named("/Pattern");
        (op == "SCN" ? s_.stroke : s_.fill).pattern = pat.isStream() || pat.isDictionary() ? pat : Obj();
      }
    } else if (op == "sh") {
      shading(named("/Shading"));
    } else if (op == "gs") {
      look();
    } else if (op == "Do") {
      draw();
    } else if (op == "Tf" && args_.size() >= 2) {
      args_.pop_back();
      s_.font = named("/Font");
    } else if (op == "Tr" && !args_.empty() && args_.back().isInteger()) {
      s_.mode = static_cast<int>(args_.back().getIntValue() & 7);
    } else if (op == "Tj" || op == "TJ" || op == "'" || op == "\"") {
      show();
    }
  }

  struct Split {
    bool wide = false;
    std::vector<CmapSpace> spaces;
  };
  Collector& c_;
  Obj res_;
  int depth_;
  Found& found_;
  State s_;
  std::vector<State> stack_;
  size_t over_ = 0;
  std::vector<Obj> args_;
  std::map<int, Split> spaces_;
};

Found Collector::scan(Obj content, Obj res, int depth) {
  Found f;
  Reader r(*this, res, depth, f);
  try {
    if (content.isStream()) Obj::parseContentStream(content, &r);
    else content.parsePageContents(&r);
  } catch (const std::exception&) {
  }
  return f;
}

struct Sheet {
  double w = 0, h = 0;
  std::string content;
  Obj res;
};

std::string num(double v) { return fmtFixed(std::isfinite(v) ? v : 0, 5); }

Obj oneOf(const char* kind, const char* name, Obj value) {
  Obj in = Obj::newDictionary();
  in.replaceKey(name, value);
  Obj res = Obj::newDictionary();
  res.replaceKey(kind, in);
  return res;
}

struct Channels {
  std::vector<std::string> names;
  std::vector<std::pair<double, double>> range;
  std::vector<double> rest;
};

Channels channelsOf(Obj cs, Json& facts) {
  Channels ch;
  auto letters = [&](const char* s, double rest) {
    for (const char* p = s; *p; ++p) {
      ch.names.push_back(std::string(1, *p));
      ch.range.push_back({0, 1});
      ch.rest.push_back(rest);
    }
  };
  std::string n = nameOf(cs);
  Obj arr = cs.isArray() ? cs : Obj();
  if (arr.isInitialized()) n = nameOf(arr.getArrayItem(0));
  Obj one = arr.isInitialized() && arr.getArrayNItems() > 1 ? arr.getArrayItem(1) : Obj();
  put(facts, "type", text(n.empty() ? "" : n.substr(1)));
  auto lab = [&](Obj r, size_t at) {
    ch.names = {"L", "a", "b"};
    ch.range = {{0, 100}, {-100, 100}, {-100, 100}};
    ch.rest = {60, 0, 0};
    for (int i = 0; r.isArray() && r.getArrayNItems() == static_cast<int>(6 - at) && i < 2; ++i) {
      int k = static_cast<int>(2 - at) + i * 2;
      ch.range[static_cast<size_t>(i) + 1] = {numOf(r.getArrayItem(k), -100), numOf(r.getArrayItem(k + 1), 100)};
    }
  };
  if (n == "/DeviceGray" || n == "/CalGray") letters("K", 0);
  else if (n == "/DeviceRGB" || n == "/CalRGB") letters("RGB", 0);
  else if (n == "/DeviceCMYK") letters("CMYK", 0);
  else if (n == "/Lab" && one.isDictionary()) lab(one.getKey("/Range"), 2);
  if (one.isDictionary() && n[1] != 'D') {
    putNumbers(facts, "whitePoint", one.getKey("/WhitePoint"));
    putNumbers(facts, "blackPoint", one.getKey("/BlackPoint"));
    if (one.getKey("/Gamma").isNumber()) putNumber(facts, "gamma", one.getKey("/Gamma"));
    else putNumbers(facts, "gamma", one.getKey("/Gamma"));
    putNumbers(facts, "matrix", one.getKey("/Matrix"));
  }
  if (n == "/ICCBased" && one.isStream()) {
    std::string bytes = dataOf(one);
    int comps = static_cast<int>(numOf(one.getDict().getKey("/N"), 0));
    std::string space = bytes.size() > 20 ? bytes.substr(16, 4) : std::string();
    std::string desc = iccDescription(bytes);
    if (!desc.empty()) put(facts, "profile", text(desc));
    if (bytes.size() > 20) {
      put(facts, "space", text(space));
      put(facts, "class", text(bytes.substr(12, 4)));
      put(facts, "version", text(std::to_string(static_cast<unsigned char>(bytes[8])) + "." + std::to_string(static_cast<unsigned char>(bytes[9]) >> 4)));
    }
    put(facts, "size", number(static_cast<double>(bytes.size())));
    if (space == "Lab ") lab(one.getDict().getKey("/Range"), 0);
    else if (comps == 1) letters("K", 0);
    else if (comps == 3) letters("RGB", 0);
    else if (comps == 4) letters("CMYK", 0);
  }
  if ((n == "/Separation" || n == "/DeviceN") && arr.getArrayNItems() >= 4) {
    for (int i = 0; i < (one.isArray() ? one.getArrayNItems() : 1); ++i) {
      std::string c = nameOf(one.isArray() ? one.getArrayItem(i) : one);
      ch.names.push_back(c.empty() ? c : c.substr(1));
      ch.range.push_back({0, 1});
      ch.rest.push_back(0);
    }
    Obj alt = arr.getArrayItem(2);
    std::string base = nameOf(alt.isArray() && alt.getArrayNItems() ? alt.getArrayItem(0) : alt);
    if (!base.empty()) put(facts, "alternate", text(base.substr(1)));
    auto fn = PdfFunction::loadArray(arr.getArrayItem(3));
    size_t many = ch.names.size();
    if (fn && fn->outputs() <= 32 && fn->inputs() == static_cast<int>(many) && many <= 32) {
      Json full = list();
      for (size_t i = 0; i < many; ++i) {
        std::vector<double> in(many, 0.0);
        double out[32] = {0};
        in[i] = 1;
        if (!fn->compute(in.data(), out)) break;
        Json row = list();
        for (int k = 0; k < fn->outputs(); ++k) row.arr.push_back(number(out[k]));
        full.arr.push_back(row);
      }
      if (full.arr.size() == many) put(facts, "full", full);
    }
    if (arr.getArrayNItems() > 4 && arr.getArrayItem(4).isDictionary()) putName(facts, "subtype", arr.getArrayItem(4).getKey("/Subtype"));
  }
  Json names = list();
  for (const std::string& s : ch.names) names.arr.push_back(text(s));
  put(facts, "channels", names);
  return ch;
}

void colorItem(Item& it, Obj base, Json& facts, std::vector<Sheet>& sheets) {
  Obj cs = it.obj;
  Sheet s;
  s.res = oneOf("/ColorSpace", "/C", cs);
  s.content = "/C cs\n";
  std::string fam = cs.isArray() ? nameOf(cs.getArrayItem(0)) : std::string();
  if ((fam == "/Indexed" || fam == "/I") && cs.getArrayNItems() >= 4) {
    int count = static_cast<int>(std::clamp(numOf(cs.getArrayItem(2), 0), 0.0, 255.0)) + 1;
    put(facts, "type", text("Indexed"));
    put(facts, "entries", number(count));
    if (it.color >= 0) put(facts, "base", number(it.color));
    if (cs.getArrayItem(1).isName() && base.isInitialized()) {
      cs = cs.shallowCopy();
      cs.setArrayItem(1, base);
      s.res = oneOf("/ColorSpace", "/C", cs);
    }
    const int across = 32;
    int down = (count + across - 1) / across;
    s.w = across * 10;
    s.h = down * 10;
    for (int i = 0; i < count; ++i) {
      s.content += std::to_string(i) + " sc " + num(i % across * 10) + " " + num(s.h - (i / across + 1) * 10) + " 9.5 9.5 re f\n";
    }
    sheets.push_back(s);
    return;
  }
  Channels ch = channelsOf(cs, facts);
  if (ch.names.empty() || ch.names.size() > 32) return;
  const int steps = 11;
  s.w = steps * 22;
  s.h = static_cast<double>(ch.names.size()) * 18;
  for (size_t r = 0; r < ch.names.size(); ++r) {
    for (int i = 0; i < steps; ++i) {
      for (size_t k = 0; k < ch.names.size(); ++k) {
        double v = k == r ? ch.range[k].first + (ch.range[k].second - ch.range[k].first) * i / (steps - 1) : ch.rest[k];
        s.content += num(v) + " ";
      }
      s.content += "scn " + num(i * 22) + " " + num(s.h - static_cast<double>(r + 1) * 18) + " 22 18 re f\n";
    }
  }
  sheets.push_back(s);
}

void fontItem(Item& it, Json& facts, std::vector<Sheet>& sheets) {
  Obj f = it.obj;
  std::string sub = nameOf(f.getKey("/Subtype"));
  const bool wide = sub == "/Type0", type3 = sub == "/Type3";
  Obj kid = f;
  if (wide) {
    Obj df = f.getKey("/DescendantFonts");
    kid = df.isArray() && df.getArrayNItems() ? df.getArrayItem(0) : Obj();
  }
  if (!kid.isDictionary()) kid = f;
  std::string name = nameOf(f.getKey("/BaseFont"));
  name = name.empty() ? nameOf(f.getKey("/Name")) : name;
  if (name.empty() && kid.getKey("/FontDescriptor").isDictionary()) name = nameOf(kid.getKey("/FontDescriptor").getKey("/FontName"));
  name = name.empty() ? name : name.substr(1);
  bool subset = name.size() > 7 && name[6] == '+' && std::all_of(name.begin(), name.begin() + 6, [](char c) { return c >= 'A' && c <= 'Z'; });
  put(facts, "name", text(subset ? name.substr(7) : name));
  put(facts, "subset", flag(subset));
  put(facts, "type", text(sub.empty() ? sub : sub.substr(1)));
  if (wide) {
    putName(facts, "kid", kid.getKey("/Subtype"));
    Obj info = kid.getKey("/CIDSystemInfo");
    if (info.isDictionary() && info.getKey("/Registry").isString() && info.getKey("/Ordering").isString()) {
      put(facts, "collection", text(info.getKey("/Registry").getUTF8Value() + "-" + info.getKey("/Ordering").getUTF8Value() + "-" +
                                    std::to_string(static_cast<int>(numOf(info.getKey("/Supplement"), 0)))));
    }
  }
  Obj enc = f.getKey("/Encoding");
  std::string encoding = nameOf(enc);
  if (enc.isDictionary()) {
    encoding = nameOf(enc.getKey("/BaseEncoding"));
    put(facts, "ownEncoding", flag(enc.getKey("/Differences").isArray()));
  } else if (enc.isStream()) {
    encoding = nameOf(enc.getDict().getKey("/CMapName"));
  }
  if (!encoding.empty()) put(facts, "encoding", text(encoding.substr(1)));
  put(facts, "unicode", flag(f.getKey("/ToUnicode").isStream()));
  Obj desc = kid.getKey("/FontDescriptor");
  std::string program;
  if (desc.isDictionary()) {
    if (desc.getKey("/FontFile").isStream()) program = "Type 1";
    if (desc.getKey("/FontFile2").isStream()) program = "TrueType";
    Obj three = desc.getKey("/FontFile3");
    if (three.isStream()) {
      std::string k = nameOf(three.getDict().getKey("/Subtype"));
      program = k == "/OpenType" ? "OpenType" : "CFF";
    }
    for (const char* k : {"/Flags", "/ItalicAngle", "/Ascent", "/Descent", "/Leading", "/CapHeight", "/XHeight", "/StemV",
                          "/StemH", "/AvgWidth", "/MaxWidth", "/MissingWidth", "/FontWeight"}) {
      putNumber(facts, k + 1, desc.getKey(k));
    }
    putNumbers(facts, "FontBBox", desc.getKey("/FontBBox"));
    putName(facts, "FontStretch", desc.getKey("/FontStretch"));
    if (desc.getKey("/FontFamily").isString()) put(facts, "FontFamily", text(desc.getKey("/FontFamily").getUTF8Value()));
  }
  put(facts, "embedded", flag(!program.empty() || type3));
  if (!program.empty()) put(facts, "program", text(program));
  bool vertical = wide && (encoding.size() > 2 && encoding.compare(encoding.size() - 2, 2, "-V") == 0);
  if (enc.isStream() && numOf(enc.getDict().getKey("/WMode"), 0) == 1) vertical = true;
  if (vertical) put(facts, "vertical", flag(true));

  FontReading read = readFont(f);
  std::map<uint32_t, int> cids;
  std::vector<CmapSpace> spaces;
  bool coded = wide && loadEncodingCmap(enc, spaces, cids);
  SimpleEncoding names;
  int flags = desc.isDictionary() ? static_cast<int>(numOf(desc.getKey("/Flags"), 0)) : 0;
  if (!wide) names = readEncoding(f, (flags & 4) != 0);
  double unit = read.scale;
  std::vector<double> known;
  if (!wide && !f.getKey("/Widths").isArray() && simpleFontAdvances(f, known)) {
    for (size_t i = 0; i < known.size(); ++i) read.widths[static_cast<uint32_t>(i)] = known[i];
  }
  double size = 22;
  if (type3) {
    double most = 0;
    Bounds b;
    Mat m = matrixOf(f.getKey("/FontMatrix"));
    Obj box = f.getKey("/FontBBox");
    if (box.isArray() && box.getArrayNItems() == 4) {
      m.e = m.f = 0;
      for (int i = 0; i < 4; ++i) b.add(m, numOf(box.getArrayItem(i & 1 ? 2 : 0), 0), numOf(box.getArrayItem(i & 2 ? 3 : 1), 0));
      if (b.good()) most = std::max(b.w(), b.h());
    }
    for (uint32_t c : it.codes) most = std::max(most, std::fabs(read.width(c)));
    size = most > 1e-9 ? 26 / most : 22;
  }
  std::vector<uint32_t> codes(it.codes.begin(), it.codes.end());
  put(facts, "used", number(static_cast<double>(codes.size())));
  if (codes.size() > kMostCodes) codes.resize(kMostCodes);
  Json cells = list();
  Sheet s;
  for (size_t i = 0; i < codes.size(); ++i) {
    const size_t at = i % (kColumns * kRows);
    if (at == 0) {
      size_t left = std::min<size_t>(codes.size() - i, kColumns * kRows);
      s = Sheet();
      s.res = oneOf("/Font", "/F", f);
      s.w = kColumns * kCell;
      s.h = static_cast<double>((left + kColumns - 1) / kColumns) * kCell;
      s.content = "BT /F " + num(size) + " Tf 0 g\n";
    }
    bool shortCode = (codes[i] >> 31) != 0;
    uint32_t code = codes[i] & 0x7FFFFFFFu;
    int bytes = !wide || shortCode ? 1 : code > 0xFFFFFF ? 4 : code > 0xFFFF ? 3 : 2;
    char hex[16];
    std::snprintf(hex, sizeof hex, "%0*X", bytes * 2, code);
    uint32_t cid = code;
    if (coded) {
      auto c = cids.find(code);
      cid = c == cids.end() ? 0 : static_cast<uint32_t>(c->second);
    }
    double wide1 = read.width(cid) * size;
    double x = static_cast<double>(at % kColumns) * kCell + (vertical ? kCell / 2 : (kCell - wide1) / 2);
    double y = s.h - static_cast<double>(at / kColumns + 1) * kCell + 12 + (vertical ? 0.88 * size : 0);
    s.content += "1 0 0 1 " + num(x) + " " + num(y) + " Tm <" + hex + "> Tj\n";
    Json cell = record();
    put(cell, "code", text(hex));
    auto u = read.uni.find(code);
    if (u != read.uni.end()) put(cell, "text", text(u->second));
    if (!wide) {
      std::string g = names.diffs[code & 0xFF];
      if (g.empty() && names.base) {
        g = unicodeToAglName(names.base(static_cast<int>(code & 0xFF)));
        if (!g.empty()) g = "/" + g;
      }
      if (g.size() > 1) put(cell, "name", text(g.substr(1)));
    }
    put(cell, "width", number(std::round(read.width(cid) / (type3 ? 1 : unit) * 100) / 100));
    cells.arr.push_back(cell);
    if (at == kColumns * kRows - 1 || i + 1 == codes.size()) {
      s.content += "ET";
      sheets.push_back(s);
    }
  }
  put(facts, "cells", cells);
}

void imageItem(Item& it, Json& facts, std::vector<Sheet>& sheets) {
  Obj d = it.obj.getDict();
  double w = numOf(d.getKey("/Width"), 0), h = numOf(d.getKey("/Height"), 0);
  put(facts, "width", number(w));
  put(facts, "height", number(h));
  bool mask = d.getKey("/ImageMask").isBool() && d.getKey("/ImageMask").getBoolValue();
  put(facts, "bits", number(mask ? 1 : numOf(d.getKey("/BitsPerComponent"), 0)));
  put(facts, "mask", flag(mask));
  put(facts, "inline", flag(d.hasKey("/KuraInline")));
  put(facts, "soft", flag(d.getKey("/SMask").isStream()));
  if (d.getKey("/Mask").isStream()) put(facts, "cutout", text("shape"));
  if (d.getKey("/Mask").isArray()) put(facts, "cutout", text("color"));
  put(facts, "interpolate", flag(d.getKey("/Interpolate").isBool() && d.getKey("/Interpolate").getBoolValue()));
  putName(facts, "intent", d.getKey("/Intent"));
  if (it.color >= 0) put(facts, "color", number(it.color));
  Json filters = list();
  Obj fl = d.getKey("/Filter");
  if (fl.isName()) filters.arr.push_back(text(fl.getName().substr(1)));
  for (int i = 0; fl.isArray() && i < fl.getArrayNItems(); ++i) {
    if (fl.getArrayItem(i).isName()) filters.arr.push_back(text(fl.getArrayItem(i).getName().substr(1)));
  }
  put(facts, "filters", filters);
  Obj parms = d.getKey("/DecodeParms");
  if (parms.isArray() && parms.getArrayNItems()) parms = parms.getArrayItem(parms.getArrayNItems() - 1);
  if (parms.isDictionary()) putNumber(facts, "fax", parms.getKey("/K"));
  try {
    put(facts, "size", number(static_cast<double>(it.obj.getRawStreamData()->getSize())));
  } catch (const std::exception&) {
  }
  if (w < 1 || h < 1) return;
  Sheet s;
  double k = kPicture / std::max(w, h);
  s.w = std::max(w * k, 1.0);
  s.h = std::max(h * k, 1.0);
  s.res = it.res.isDictionary() ? it.res.shallowCopy() : Obj::newDictionary();
  s.res.replaceKey("/XObject", oneOf("/X", "/I", it.obj).getKey("/X"));
  s.content = "0 g " + num(s.w) + " 0 0 " + num(s.h) + " 0 0 cm /I Do";
  sheets.push_back(s);
}

Bounds meshBounds(Obj sh, int type) {
  Bounds b;
  Obj d = sh.getDict();
  Obj dec = d.getKey("/Decode");
  int bc = static_cast<int>(numOf(d.getKey("/BitsPerCoordinate"), 0)), bp = static_cast<int>(numOf(d.getKey("/BitsPerComponent"), 0));
  int bf = type == 5 ? 0 : static_cast<int>(numOf(d.getKey("/BitsPerFlag"), 0));
  if (!dec.isArray() || dec.getArrayNItems() < 6 || bc < 1 || bc > 32 || bp < 1 || bp > 16 || bf < 0 || bf > 8) return b;
  double x0 = numOf(dec.getArrayItem(0), 0), x1 = numOf(dec.getArrayItem(1), 1);
  double y0 = numOf(dec.getArrayItem(2), 0), y1 = numOf(dec.getArrayItem(3), 1);
  int comps = (dec.getArrayNItems() - 4) / 2;
  std::string data = dataOf(sh);
  size_t bit = 0, all = data.size() * 8;
  auto read = [&](int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; ++i, ++bit) {
      v <<= 1;
      if (bit < all) v |= (static_cast<unsigned char>(data[bit / 8]) >> (7 - bit % 8)) & 1u;
    }
    return v;
  };
  const double most = std::pow(2.0, bc) - 1;
  while (bit < all) {
    uint64_t edge = bf ? read(bf) & 3 : 0;
    int points = type < 6 ? 1 : (type == 6 ? 12 : 16) - (edge ? 4 : 0);
    int colors = type < 6 ? 1 : edge ? 2 : 4;
    if (bit + static_cast<size_t>(points) * 2 * static_cast<size_t>(bc) > all) break;
    for (int i = 0; i < points; ++i) {
      double x = static_cast<double>(read(bc)) / most, y = static_cast<double>(read(bc)) / most;
      b.add(x0 + (x1 - x0) * x, y0 + (y1 - y0) * y);
    }
    bit += static_cast<size_t>(colors * comps * bp);
    bit = (bit + 7) / 8 * 8;
  }
  return b;
}

void shadingItem(Item& it, Json& facts, std::vector<Sheet>& sheets) {
  Obj sh = it.obj;
  Obj d = sh.isStream() ? sh.getDict() : sh;
  int type = static_cast<int>(numOf(d.getKey("/ShadingType"), 0));
  put(facts, "type", number(type));
  putNumbers(facts, "box", d.getKey("/BBox"));
  putNumbers(facts, "coords", d.getKey("/Coords"));
  putNumbers(facts, "domain", d.getKey("/Domain"));
  putNumbers(facts, "extend", d.getKey("/Extend"));
  putNumbers(facts, "matrix", d.getKey("/Matrix"));
  putNumbers(facts, "decode", d.getKey("/Decode"));
  putNumber(facts, "coordinateBits", d.getKey("/BitsPerCoordinate"));
  putNumber(facts, "componentBits", d.getKey("/BitsPerComponent"));
  put(facts, "background", flag(d.getKey("/Background").isArray()));
  if (it.color >= 0) put(facts, "color", number(it.color));
  Bounds b;
  Obj c = d.getKey("/Coords");
  auto at = [&](Obj a, int i, double dflt) { return a.isArray() && i < a.getArrayNItems() ? numOf(a.getArrayItem(i), dflt) : dflt; };
  if (type == 1) {
    Obj dom = d.getKey("/Domain");
    Mat m = matrixOf(d.getKey("/Matrix"));
    for (int i = 0; i < 4; ++i) b.add(m, at(dom, i & 1, i & 1), at(dom, 2 + (i >> 1), i >> 1));
  } else if (type == 2) {
    b.add(at(c, 0, 0), at(c, 1, 0));
    b.add(at(c, 2, 0), at(c, 3, 0));
    double side = std::max(b.w(), b.h()) * 0.4;
    double gx = std::max(0.0, side - b.w()) / 2, gy = std::max(0.0, side - b.h()) / 2;
    b = {b.x0 - gx, b.y0 - gy, b.x1 + gx, b.y1 + gy};
  } else if (type == 3) {
    for (int i = 0; i < 2; ++i) {
      double r = std::fabs(at(c, i * 3 + 2, 0));
      b.add(at(c, i * 3, 0) - r, at(c, i * 3 + 1, 0) - r);
      b.add(at(c, i * 3, 0) + r, at(c, i * 3 + 1, 0) + r);
    }
  } else if (type >= 4 && type <= 7 && sh.isStream()) {
    b = meshBounds(sh, type);
  }
  if (!b.good()) return;
  Obj copy = sh.isStream() ? sh.copyStream() : sh.shallowCopy();
  (copy.isStream() ? copy.getDict() : copy).removeKey("/BBox");
  Sheet s;
  double k = kPicture / std::max(b.w(), b.h());
  s.w = std::max(b.w() * k, 1.0);
  s.h = std::max(b.h() * k, 1.0);
  s.res = it.res.isDictionary() ? it.res.shallowCopy() : Obj::newDictionary();
  s.res.replaceKey("/Shading", oneOf("/X", "/S", copy).getKey("/X"));
  char m[160];
  std::snprintf(m, sizeof m, "%.9f 0 0 %.9f %.5f %.5f cm /S sh", k, k, -b.x0 * k, -b.y0 * k);
  s.content = m;
  sheets.push_back(s);
}

bool boxOf(Obj box, const Mat& m, Bounds& b) {
  if (!box.isArray() || box.getArrayNItems() != 4) return false;
  for (int i = 0; i < 4; ++i) b.add(m, numOf(box.getArrayItem(i & 1 ? 2 : 0), 0), numOf(box.getArrayItem(i & 2 ? 3 : 1), 0));
  return b.good();
}

void patternItem(Item& it, Json& facts, std::vector<Sheet>& sheets) {
  Obj d = it.obj.getDict();
  putNumbers(facts, "box", d.getKey("/BBox"));
  putNumbers(facts, "matrix", d.getKey("/Matrix"));
  putNumber(facts, "stepX", d.getKey("/XStep"));
  putNumber(facts, "stepY", d.getKey("/YStep"));
  putNumber(facts, "tiling", d.getKey("/TilingType"));
  const bool plain = numOf(d.getKey("/PaintType"), 1) == 2;
  put(facts, "colored", flag(!plain));
  Mat m = matrixOf(d.getKey("/Matrix"));
  Bounds box;
  if (!boxOf(d.getKey("/BBox"), Mat(), box)) return;
  double sx = std::fabs(numOf(d.getKey("/XStep"), 0)), sy = std::fabs(numOf(d.getKey("/YStep"), 0));
  if (sx < 1e-9) sx = box.w();
  if (sy < 1e-9) sy = box.h();
  double across = std::max(sx * std::hypot(m.a, m.b), sy * std::hypot(m.c, m.d));
  if (!(across > 1e-9) || !std::isfinite(across)) return;
  double k = kPicture / (2.5 * across);
  Obj copy = it.obj.copyStream();
  Obj mx = Obj::newArray();
  for (double v : {m.a * k, m.b * k, m.c * k, m.d * k, 0.0, 0.0}) mx.appendItem(Obj::newReal(v, 9));
  copy.getDict().replaceKey("/Matrix", mx);
  if (!d.getKey("/Resources").isDictionary() && it.res.isDictionary()) copy.getDict().replaceKey("/Resources", it.res);
  Sheet s;
  s.w = s.h = kPicture;
  s.res = oneOf("/Pattern", "/P", copy);
  Obj cs = Obj::newArray();
  cs.appendItem(Obj::newName("/Pattern"));
  if (plain) cs.appendItem(Obj::newName("/DeviceGray"));
  s.res.replaceKey("/ColorSpace", oneOf("/X", "/C", cs).getKey("/X"));
  s.content = std::string("/C cs ") + (plain ? "0 " : "") + "/P scn 0 0 " + num(s.w) + " " + num(s.h) + " re f";
  sheets.push_back(s);
}

void reach(Obj form, Obj outer, const Mat& at, Bounds& b, int depth) {
  if (depth > 6 || !form.isStream()) return;
  ContentOps found;
  try {
    Obj::parseContentStream(form, &found);
  } catch (const std::exception&) {
    return;
  }
  Obj own = form.getDict().getKey("/Resources");
  Obj res = own.isDictionary() ? own : outer;
  Obj named = res.isDictionary() ? res.getKey("/XObject") : Obj();
  Mat now = at, line;
  double size = 0;
  std::vector<Mat> kept;
  auto toMat = [](const std::vector<double>& n) {
    Mat m;
    if (n.size() == 6) m.a = n[0], m.b = n[1], m.c = n[2], m.d = n[3], m.e = n[4], m.f = n[5];
    return m;
  };
  for (const ContentOp& o : found.ops) {
    const std::vector<double>& n = o.n;
    if (o.op == "q") kept.push_back(now);
    else if (o.op == "Q" && !kept.empty()) now = kept.back(), kept.pop_back();
    else if (o.op == "cm") now = mul(toMat(n), now);
    else if (o.op == "BT") line = Mat();
    else if (o.op == "Tm") line = toMat(n);
    else if ((o.op == "Td" || o.op == "TD") && n.size() == 2) line = mul(toMat({1, 0, 0, 1, n[0], n[1]}), line);
    else if (o.op == "Tf" && !n.empty()) size = n.back();
    else if (o.op == "Tj" || o.op == "TJ" || o.op == "'" || o.op == "\"") b.add(mul(line, now), 0, 0), b.add(mul(line, now), size, size);
    else if (o.op == "re" && n.size() == 4) {
      for (int k = 0; k < 4; ++k) b.add(now, n[0] + (k & 1) * n[2], n[1] + (k >> 1) * n[3]);
    } else if (o.op == "m" || o.op == "l" || o.op == "c" || o.op == "v" || o.op == "y") {
      for (size_t k = 0; k + 1 < n.size(); k += 2) b.add(now, n[k], n[k + 1]);
    } else if (o.op == "Do" && named.isDictionary() && named.getKey(o.name).isStream()) {
      Obj x = named.getKey(o.name);
      Bounds whole;
      if (nameIs(x.getDict().getKey("/Subtype"), "/Image")) {
        for (int k = 0; k < 4; ++k) b.add(now, k & 1, k >> 1);
      } else if (boxOf(x.getDict().getKey("/BBox"), matrixOf(x.getDict().getKey("/Matrix")), whole) && std::max(whole.w(), whole.h()) <= kEndless) {
        for (int k = 0; k < 4; ++k) b.add(now, k & 1 ? whole.x1 : whole.x0, k >> 1 ? whole.y1 : whole.y0);
      } else {
        reach(x, res, mul(matrixOf(x.getDict().getKey("/Matrix")), now), b, depth + 1);
      }
    }
  }
}

void formItem(Item& it, Json& facts, std::vector<Sheet>& sheets) {
  Obj d = it.obj.getDict();
  putNumbers(facts, "box", d.getKey("/BBox"));
  putNumbers(facts, "matrix", d.getKey("/Matrix"));
  Obj g = d.getKey("/Group");
  if (g.isDictionary() && nameIs(g.getKey("/S"), "/Transparency")) {
    auto yes = [&](const char* k) { return g.getKey(k).isBool() && g.getKey(k).getBoolValue(); };
    put(facts, "group", flag(true));
    put(facts, "isolated", flag(yes("/I")));
    put(facts, "knockout", flag(yes("/K")));
    Obj cs = g.getKey("/CS");
    std::string family = nameOf(cs.isArray() && cs.getArrayNItems() ? cs.getArrayItem(0) : cs);
    if (family.size() > 1) put(facts, "groupColor", text(family.substr(1)));
  }
  Bounds b;
  if (!boxOf(d.getKey("/BBox"), matrixOf(d.getKey("/Matrix")), b)) return;
  if (std::max(b.w(), b.h()) > kEndless) {
    Bounds used;
    reach(it.obj, it.res, matrixOf(d.getKey("/Matrix")), used, 0);
    if (used.good() && used.w() < b.w() && used.h() < b.h()) b = used;
  }
  put(facts, "width", number(b.w()));
  put(facts, "height", number(b.h()));
  Sheet s;
  double k = kPicture / std::max(b.w(), b.h());
  s.w = std::max(b.w() * k, 1.0);
  s.h = std::max(b.h() * k, 1.0);
  s.res = it.res.isDictionary() ? it.res.shallowCopy() : Obj::newDictionary();
  s.res.replaceKey("/XObject", oneOf("/X", "/X", it.obj).getKey("/X"));
  char m[160];
  std::snprintf(m, sizeof m, "%.9f 0 0 %.9f %.5f %.5f cm /X Do", k, k, -b.x0 * k, -b.y0 * k);
  s.content = m;
  sheets.push_back(s);
}

Json documentFacts(Ctx& ctx, int pages) {
  Json doc = record();
  std::string v = ctx.pdf.getPDFVersion();
  Obj root = ctx.pdf.getRoot();
  std::string later = nameOf(root.getKey("/Version"));
  if (later.size() > 1 && later.substr(1) > v) v = later.substr(1);
  put(doc, "version", text(v));
  put(doc, "pages", number(pages));
  Json info = record();
  Obj in = ctx.pdf.getTrailer().getKey("/Info");
  for (const std::string& k : in.isDictionary() ? in.getKeys() : std::set<std::string>()) {
    Obj val = in.getKey(k);
    if (val.isString()) put(info, latinSafe(k.substr(1)).c_str(), text(val.getUTF8Value()));
    if (val.isName()) put(info, latinSafe(k.substr(1)).c_str(), text(val.getName().substr(1)));
  }
  put(doc, "info", info);
  Json intents = list();
  Obj ois = root.getKey("/OutputIntents");
  for (int i = 0; ois.isArray() && i < ois.getArrayNItems(); ++i) {
    Obj oi = ois.getArrayItem(i);
    if (!oi.isDictionary()) continue;
    Json one = record();
    putName(one, "type", oi.getKey("/S"));
    for (const char* k : {"/OutputConditionIdentifier", "/OutputCondition", "/Info", "/RegistryName"}) {
      if (oi.getKey(k).isString()) put(one, k + 1, text(oi.getKey(k).getUTF8Value()));
    }
    if (oi.getKey("/DestOutputProfile").isStream()) put(one, "profile", text(iccDescription(dataOf(oi.getKey("/DestOutputProfile")))));
    intents.arr.push_back(one);
  }
  put(doc, "intents", intents);
  return doc;
}

void lookAtInline(QPDF& pdf, std::vector<QPDFPageObjectHelper> pages) {
  const size_t before = pdf.getObjectCount();
  externalizeInlineImagesOnce(pages, 0);
  for (size_t id = before + 1; id <= pdf.getObjectCount(); ++id) {
    Obj o = pdf.getObject(static_cast<int>(id), 0);
    if (o.isStream() && nameIs(o.getDict().getKey("/Subtype"), "/Image")) o.getDict().replaceKey("/KuraInline", Obj::newBool(true));
  }
}

void writeSheets(Ctx& ctx, std::vector<Sheet>& sheets) {
  Obj root = ctx.pdf.getRoot();
  Obj kids = Obj::newArray();
  Obj tree = ctx.pdf.makeIndirectObject(Obj::newDictionary());
  for (Sheet& s : sheets) {
    Obj p = Obj::newDictionary();
    p.replaceKey("/Type", Obj::newName("/Page"));
    p.replaceKey("/Parent", tree);
    p.replaceKey("/MediaBox", Obj::newFromRectangle({0, 0, s.w, s.h}));
    p.replaceKey("/Resources", s.res);
    p.replaceKey("/Contents", ctx.pdf.newStream(s.content));
    kids.appendItem(ctx.pdf.makeIndirectObject(p));
  }
  tree.replaceKey("/Type", Obj::newName("/Pages"));
  tree.replaceKey("/Count", Obj::newInteger(kids.getArrayNItems()));
  tree.replaceKey("/Kids", kids);
  for (const std::string& k : root.getKeys()) {
    if (k != "/Type" && k != "/OutputIntents") root.removeKey(k);
  }
  root.replaceKey("/Pages", tree);
  ctx.pdf.getTrailer().removeKey("/Info");
  QPDFWriter w(ctx.pdf);
  w.setOutputMemory();
  w.setPreserveEncryption(false);
  w.setDecodeLevel(qpdf_dl_none);
  w.setCompressStreams(true);
  w.setObjectStreamMode(qpdf_o_generate);
  w.write();
  auto buf = w.getBufferSharedPointer();
  ctx.res.pdf.assign(buf->getBuffer(), buf->getBuffer() + buf->getSize());
}
}

void passInventory(Ctx& ctx) {
  std::set<std::string> wanted;
  for (size_t at = 0; at <= ctx.opt.inventory.size();) {
    size_t end = std::min(ctx.opt.inventory.find(',', at), ctx.opt.inventory.size());
    wanted.insert(ctx.opt.inventory.substr(at, end - at));
    at = end + 1;
  }
  const bool all = wanted.count("all") > 0;
  auto wants = [&](const std::string& k) { return all || wanted.count(k) > 0; };
  Collector c;
  std::vector<QPDFPageObjectHelper> pages = QPDFPageDocumentHelper(ctx.pdf).getAllPages();
  const int count = static_cast<int>(pages.size());
  Json document = documentFacts(ctx, count);
  Obj meta = ctx.pdf.getRoot().getKey("/Metadata");
  std::string xmp = wants("metadata") && meta.isStream() ? dataOf(meta) : std::string();
  const int black = c.color(Obj::newName("/DeviceGray"), Obj());
  if (wants("images")) {
    std::vector<QPDFPageObjectHelper> some;
    for (int i = 0; i < count; ++i) {
      if (pageWanted(ctx.opt.pageRange, i + 1, count)) some.push_back(pages[static_cast<size_t>(i)]);
    }
    lookAtInline(ctx.pdf, some);
  }
  for (int i = 0; i < count; ++i) {
    if (!pageWanted(ctx.opt.pageRange, i + 1, count)) continue;
    QPDFPageObjectHelper& ph = pages[static_cast<size_t>(i)];
    auto count1 = [&](const Found& f) {
      for (int id : f.items) c.items[static_cast<size_t>(id)].pages.insert(i + 1);
      if (f.usesFill || f.usesStroke) c.items[static_cast<size_t>(black)].pages.insert(i + 1);
    };
    Obj res = ph.getAttribute("/Resources", false);
    count1(c.scan(ph.getObjectHandle(), res, 0));
    Obj annots = ph.getObjectHandle().getKey("/Annots");
    for (int k = 0; annots.isArray() && k < annots.getArrayNItems(); ++k) {
      for (Obj& st : normalAppearanceStreams(annots.getArrayItem(k))) count1(c.form(st, res, "f" + c.keyOf(st), 0));
    }
  }
  static const std::map<std::string, std::string> groups = {
      {"color", "colors"}, {"font", "fonts"}, {"image", "images"}, {"pattern", "patterns"},
      {"shading", "gradients"}, {"form", "forms"}, {"transparency", "transparency"}};
  std::vector<Sheet> sheets;
  Json items = list();
  for (size_t i = 0; i < c.items.size(); ++i) {
    Item it = c.items[i];
    if (it.pages.empty()) continue;
    if (!wants(groups.at(it.kind))) continue;
    if (it.kind == "image" && ctx.opt.inventoryMinPixels > 0) {
      Obj d = it.obj.getDict();
      if (std::min(numOf(d.getKey("/Width"), 0), numOf(d.getKey("/Height"), 0)) < ctx.opt.inventoryMinPixels) continue;
    }
    Json one = record(), facts = record(), on = list(), previews = list();
    const size_t first = sheets.size();
    try {
      if (it.kind == "color") colorItem(it, it.color >= 0 ? c.items[static_cast<size_t>(it.color)].obj : Obj(), facts, sheets);
      else if (it.kind == "font") fontItem(it, facts, sheets);
      else if (it.kind == "image") imageItem(it, facts, sheets);
      else if (it.kind == "pattern") patternItem(it, facts, sheets);
      else if (it.kind == "shading") shadingItem(it, facts, sheets);
      else if (it.kind == "form") formItem(it, facts, sheets);
      else {
        put(facts, "fill", number(numOf(it.obj.getKey("/ca"), 1)));
        put(facts, "stroke", number(numOf(it.obj.getKey("/CA"), 1)));
        putName(facts, "blend", it.obj.getKey("/BM"));
        putName(facts, "softMask", it.obj.getKey("/S"));
      }
    } catch (const std::exception&) {
      sheets.resize(first);
    }
    for (int p : it.pages) on.arr.push_back(number(p));
    for (size_t k = first; k < sheets.size(); ++k) previews.arr.push_back(number(static_cast<double>(k + 1)));
    put(one, "id", number(static_cast<double>(i)));
    put(one, "kind", text(it.kind));
    put(one, "pages", on);
    put(one, "previews", previews);
    put(one, "facts", facts);
    items.arr.push_back(one);
  }
  Json out = record();
  put(out, "document", document);
  put(out, "items", items);
  if (!xmp.empty() && validUtf8(xmp)) put(out, "metadata", text(xmp));
  ctx.res.inventory = jsonText(out);
  if (!sheets.empty()) writeSheets(ctx, sheets);
}
}
