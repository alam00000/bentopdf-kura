#include "objlayer.hh"

#include <qpdf/Pl_Buffer.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "images.hh"
#include "passes.hh"
#include "pdffunc.hh"
#include "profile_eval.hh"
#include "profile_events.hh"
#include "profile_spatial.hh"
#include "profile_types.hh"
#include "util.hh"

namespace pdfa {
void gatherDocumentFacts(Ctx& ctx, Events& ev);
void gatherPageFacts(Ctx& ctx, Events& ev);
void gatherResourceFacts(Ctx& ctx, const PfProfile& prof, Events& ev);

namespace {
using Key = std::vector<size_t>;

struct Op {
  size_t start = 0, end = 0;
  std::string op;
  size_t nameOff = 0, nameLen = 0;
  std::string name;
  std::vector<std::string> oc;
  size_t opOff = 0;
  size_t mate = SIZE_MAX;
  bool clips = false, stray = false, mcid = false;
};

struct Parsed {
  std::string data;
  std::vector<Op> ops;
  std::map<size_t, size_t> at;
  size_t open = 0;
  bool ok = false;
};

class Collect : public QPDFObjectHandle::ParserCallbacks {
 public:
  explicit Collect(Parsed& p) : p_(p) {}
  void handleObject(QPDFObjectHandle obj, size_t off, size_t len) override {
    if (obj.isInlineImage()) {
      inlineOff_ = off;
      return;
    }
    if (!obj.isOperator()) {
      if (obj.isDictionary() && obj.hasKey("/MCID")) o_.mcid = true;
      if (argStart_ == SIZE_MAX) {
        argStart_ = off;
        first_ = obj.isName() ? obj.getName() : std::string();
      }
      if (obj.isName()) {
        o_.name = obj.getName();
        o_.nameOff = off;
        o_.nameLen = len;
      }
      return;
    }
    std::string op = obj.getOperatorValue();
    o_.op = op;
    o_.start = argStart_ == SIZE_MAX ? off : argStart_;
    o_.end = off + len;
    o_.opOff = off;
    static const std::set<std::string> build = {"m", "l", "c", "v", "y", "h", "re"};
    static const std::set<std::string> paint = {"S", "s", "f", "F", "f*", "B", "B*", "b", "b*", "n"};
    if (op == "BI") biStart_ = o_.start;
    if (op == "EI") {
      o_.start = biStart_;
      p_.at[inlineOff_] = p_.ops.size();
    }
    if (build.count(op) && !inPath_) {
      inPath_ = true;
      pathStart_ = o_.start;
    }
    if (op == "W" || op == "W*") clips_ = true;
    if (paint.count(op)) {
      if (inPath_) o_.start = pathStart_;
      o_.clips = clips_;
      inPath_ = clips_ = false;
    }
    if (op == "q") ++p_.open;
    if (op == "Q") {
      o_.stray = p_.open == 0;
      if (!o_.stray) --p_.open;
    }
    for (const std::string& m : marks_) {
      if (!m.empty()) o_.oc.push_back(m);
    }
    if (op == "BDC" || op == "BMC") {
      marks_.push_back(op == "BDC" && first_ == "/OC" ? (o_.name.empty() || o_.name == "/OC" ? "?" : o_.name) : "");
      begun_.push_back(p_.ops.size());
    } else if (op == "EMC" && !marks_.empty()) {
      marks_.pop_back();
      p_.ops[begun_.back()].mate = p_.ops.size();
      o_.mate = begun_.back();
      begun_.pop_back();
    }
    p_.at[off] = p_.ops.size();
    p_.ops.push_back(o_);
    o_ = Op();
    argStart_ = SIZE_MAX;
    first_.clear();
  }
  void handleEOF() override {}

 private:
  Parsed& p_;
  Op o_;
  size_t argStart_ = SIZE_MAX, biStart_ = 0, inlineOff_ = SIZE_MAX, pathStart_ = 0;
  bool inPath_ = false, clips_ = false;
  std::string first_;
  std::vector<std::string> marks_;
  std::vector<size_t> begun_;
};

std::shared_ptr<Parsed> parseStreams(QPDFObjectHandle contents) {
  auto p = std::make_shared<Parsed>();
  try {
    Pl_Buffer buf("objlayer");
    std::string all;
    contents.pipeContentStreams(&buf, "objlayer", all);
    buf.finish();
    p->data = buf.getString();
    Collect col(*p);
    QPDFObjectHandle::parseContentStream(contents, &col);
    p->ok = true;
  } catch (...) {
    p->ok = false;
  }
  return p;
}

struct Node {
  std::shared_ptr<Parsed> ps;
  QPDFObjectHandle res;
  QPDFObjectHandle stream;
  QPDFObjGen og;
  std::vector<std::string> layers;
  bool ok = false;
};

void layerTitles(QPDFObjectHandle oc, std::vector<std::string>& out) {
  if (!oc.isDictionary()) return;
  QPDFObjectHandle ocgs = oc.getKey("/OCGs");
  if (ocgs.isDictionary()) layerTitles(ocgs, out);
  for (int i = 0; ocgs.isArray() && i < ocgs.getArrayNItems(); ++i) layerTitles(ocgs.getArrayItem(i), out);
  QPDFObjectHandle n = oc.getKey("/Name");
  if (!ocgs.isDictionary() && !ocgs.isArray()) out.push_back(n.isString() ? n.getUTF8Value() : std::string("?"));
}

void propertyTitles(QPDFObjectHandle res, const std::vector<std::string>& names, std::vector<std::string>& out) {
  QPDFObjectHandle props = res.isDictionary() ? res.getKey("/Properties") : QPDFObjectHandle();
  for (const std::string& nm : names) {
    size_t before = out.size();
    if (props.isDictionary() && props.hasKey(nm)) layerTitles(props.getKey(nm), out);
    if (out.size() == before) out.push_back(nm.size() > 1 && nm[0] == '/' ? nm.substr(1) : nm);
  }
}

bool showsText(const std::string& op) { return op == "Tj" || op == "TJ" || op == "'" || op == "\""; }

bool paintsPath(const std::string& op) {
  static const std::set<std::string> k = {"S", "s", "f", "F", "f*", "B", "B*", "b", "b*"};
  return k.count(op) > 0;
}

bool drawsObject(const std::string& op) {
  return showsText(op) || paintsPath(op) || op == "sh" || op == "Do" || op == "EI";
}

QPDFObjectHandle operandsOf(const Parsed& p, const Op& o) {
  try {
    return QPDFObjectHandle::parse("[" + p.data.substr(o.start, o.opOff - o.start) + "]");
  } catch (...) {
    return QPDFObjectHandle::newArray();
  }
}

struct Look {
  std::map<std::string, QPDFObjectHandle> gs;
  std::string fillSpace, fill = "0 g", strokeSpace, stroke = "0 G";
  bool fillNamed = false, strokeNamed = false;
  QPDFObjectHandle font;
  double size = 0, charSpace = 0, wordSpace = 0;
  int render = 0;

  void follow(const Parsed& p, const Op& o, QPDFObjectHandle res) {
    static const std::map<std::string, std::string> direct = {{"w", "/LW"}, {"J", "/LC"}, {"j", "/LJ"}, {"M", "/ML"},
                                                              {"ri", "/RI"}, {"i", "/FL"}, {"d", "/D"}};
    static const std::set<std::string> fills = {"g", "rg", "k", "cs", "sc", "scn"}, strokes = {"G", "RG", "K", "CS", "SC", "SCN"};
    const std::string& op = o.op;
    bool f = fills.count(op) > 0, s = strokes.count(op) > 0;
    if (f || s) {
      std::string text = p.data.substr(o.start, o.end - o.start);
      std::string& space = f ? fillSpace : strokeSpace;
      std::string& color = f ? fill : stroke;
      bool& named = f ? fillNamed : strokeNamed;
      if (op == "cs" || op == "CS") {
        space = text;
        color.clear();
        named = o.name.rfind("/Device", 0) != 0 && o.name != "/Pattern";
      } else {
        if (op != "sc" && op != "scn" && op != "SC" && op != "SCN") {
          space.clear();
          named = false;
        }
        if (!o.name.empty()) named = true;
        color = text;
      }
      return;
    }
    auto d = direct.find(op);
    if (d == direct.end() && op != "gs" && op != "Tf" && op != "Tc" && op != "Tw" && op != "Tr" && op != "\"") return;
    if (op == "gs") {
      QPDFObjectHandle all = res.getKey("/ExtGState");
      QPDFObjectHandle g = all.isDictionary() ? all.getKey(o.name) : QPDFObjectHandle::newNull();
      if (!g.isDictionary()) return;
      for (const std::string& k : g.getKeys()) gs[k] = g.getKey(k);
      if (g.hasKey("/OP") && !g.hasKey("/op")) gs["/op"] = g.getKey("/OP");
      if (g.getKey("/Font").isArray() && g.getKey("/Font").getArrayNItems() == 2) {
        font = g.getKey("/Font").getArrayItem(0);
        size = numOf(g.getKey("/Font").getArrayItem(1), 0);
      }
      return;
    }
    QPDFObjectHandle a = operandsOf(p, o);
    int n = a.getArrayNItems();
    if (n == 0) return;
    if (op == "Tf") {
      QPDFObjectHandle fd = res.getKey("/Font");
      font = fd.isDictionary() ? fd.getKey(o.name) : QPDFObjectHandle::newNull();
      size = numOf(a.getArrayItem(n - 1), 0);
    } else if (op == "Tc") {
      charSpace = numOf(a.getArrayItem(0), 0);
    } else if (op == "Tw") {
      wordSpace = numOf(a.getArrayItem(0), 0);
    } else if (op == "Tr") {
      render = static_cast<int>(numOf(a.getArrayItem(0), 0));
    } else if (op == "\"") {
      if (n < 3) return;
      wordSpace = numOf(a.getArrayItem(0), 0);
      charSpace = numOf(a.getArrayItem(1), 0);
    } else if (op == "d") {
      gs["/D"] = a;
    } else {
      gs[d->second] = a.getArrayItem(0);
    }
  }
};

QPDFObjectHandle initialState(const std::string& key) {
  static const std::map<std::string, std::string> start = {
      {"/OP", "false"}, {"/op", "false"}, {"/OPM", "0"}, {"/CA", "1"}, {"/ca", "1"}, {"/BM", "/Normal"}, {"/SMask", "/None"},
      {"/LW", "1"}, {"/LC", "0"}, {"/LJ", "0"}, {"/ML", "10"}, {"/D", "[[] 0]"}, {"/RI", "/RelativeColorimetric"},
      {"/FL", "1"}, {"/SM", "0.01"}, {"/HT", "/Default"}, {"/TR2", "/Default"}, {"/SA", "false"}, {"/AIS", "false"}};
  auto it = start.find(key);
  return it == start.end() ? QPDFObjectHandle::newNull() : QPDFObjectHandle::parse(it->second);
}

}

Widths widthsOf(QPDFObjectHandle font) {
  Widths w;
  if (!font.isDictionary()) return w;
  if (nameIs(font.getKey("/Subtype"), "/Type0")) {
    QPDFObjectHandle ds = font.getKey("/DescendantFonts");
    QPDFObjectHandle d = ds.isArray() && ds.getArrayNItems() ? ds.getArrayItem(0) : QPDFObjectHandle::newNull();
    w.bytes = 2;
    if (!d.isDictionary()) return w;
    w.dflt = numOf(d.getKey("/DW"), 1000);
    QPDFObjectHandle a = d.getKey("/W");
    for (int i = 0; a.isArray() && i + 1 < a.getArrayNItems();) {
      int first = static_cast<int>(numOf(a.getArrayItem(i), 0));
      QPDFObjectHandle next = a.getArrayItem(i + 1);
      if (next.isArray()) {
        for (int k = 0; k < next.getArrayNItems(); ++k) w.cid[first + k] = numOf(next.getArrayItem(k), 0);
        i += 2;
      } else {
        if (i + 2 >= a.getArrayNItems()) break;
        int last = std::min(static_cast<int>(numOf(next, 0)), 65535);
        for (int c = first; c <= last; ++c) w.cid[c] = numOf(a.getArrayItem(i + 2), 0);
        i += 3;
      }
    }
    w.ok = nameIs(font.getKey("/Encoding"), "/Identity-H");
    return w;
  }
  QPDFObjectHandle a = font.getKey("/Widths");
  if (a.isArray()) {
    double unit = 1;
    if (nameIs(font.getKey("/Subtype"), "/Type3")) {
      QPDFObjectHandle m = font.getKey("/FontMatrix");
      unit = m.isArray() && m.getArrayNItems() == 6 ? numOf(m.getArrayItem(0), 0.001) * 1000 : 1;
    }
    QPDFObjectHandle fd = font.getKey("/FontDescriptor");
    w.simple.assign(256, fd.isDictionary() ? numOf(fd.getKey("/MissingWidth"), 0) : 0);
    int first = static_cast<int>(numOf(font.getKey("/FirstChar"), 0));
    for (int i = 0; i < a.getArrayNItems(); ++i) {
      if (first + i >= 0 && first + i < 256) w.simple[static_cast<size_t>(first + i)] = numOf(a.getArrayItem(i), 0) * unit;
    }
    w.ok = true;
  } else {
    w.ok = simpleFontAdvances(font, w.simple);
  }
  return w;
}

namespace {
bool advanceOf(const Widths& w, const Look& look, QPDFObjectHandle args, double& back) {
  if (!w.ok || look.size == 0 || args.getArrayNItems() == 0) return false;
  QPDFObjectHandle shown = args.getArrayItem(args.getArrayNItems() - 1);
  double sum = 0;
  auto text = [&](const std::string& s) {
    for (size_t i = 0; i + static_cast<size_t>(w.bytes) <= s.size(); i += static_cast<size_t>(w.bytes)) {
      unsigned c = static_cast<unsigned char>(s[i]);
      if (w.bytes == 2) c = c << 8 | static_cast<unsigned char>(s[i + 1]);
      sum += w.of(c) + 1000 * (look.charSpace + (w.bytes == 1 && c == 32 ? look.wordSpace : 0)) / look.size;
    }
  };
  if (shown.isString()) text(shown.getStringValue());
  for (int i = 0; shown.isArray() && i < shown.getArrayNItems(); ++i) {
    QPDFObjectHandle e = shown.getArrayItem(i);
    if (e.isString()) {
      text(e.getStringValue());
    } else {
      sum -= numOf(e, 0);
    }
  }
  back = -sum;
  return true;
}

struct Layering {
  Ctx& ctx;
  ObjectChange change;
  QPDFObjectHandle ocg;
  std::string tag;
  std::vector<QPDFPageObjectHelper> all;
  std::map<Key, Node> nodes;
  std::map<QPDFObjGen, std::shared_ptr<Parsed>> formCache;
  std::set<Key> matched, known;
  std::map<Key, int> parts;
  std::set<QPDFObjGen> foreign, edited;
  std::map<QPDFObjGen, std::set<Key>> usesOf;
  std::map<std::tuple<QPDFObjGen, std::set<Key>, int>, QPDFObjectHandle> copies;
  std::map<std::string, std::string> states;
  std::map<QPDFObjGen, Widths> fontWidths;
  int skipped = 0, untouched = 0;

  enum Pass { kChange, kKeep, kDrop };

  Layering(Ctx& c, const ObjectChange& what) : ctx(c), change(what), ocg(what.layer) {
    if (ocg.isInitialized() && ocg.isIndirect()) tag = "/KuraOL" + std::to_string(ocg.getObjectID());
    all = QPDFPageDocumentHelper(c.pdf).getAllPages();
  }

  const Node& node(const Key& k) {
    auto it = nodes.find(k);
    if (it != nodes.end()) return it->second;
    Node n;
    if (k.size() == 1) {
      if (k[0] >= 1 && k[0] <= all.size()) {
        QPDFPageObjectHelper& ph = all[k[0] - 1];
        n.stream = ph.getObjectHandle();
        n.res = ph.getAttribute("/Resources", true);
        n.ps = parseStreams(n.stream.getKey("/Contents"));
        n.ok = n.ps->ok && n.res.isDictionary();
      }
    } else if (k.size() > 1) {
      Key pk(k.begin(), k.end() - 1);
      const Node& par = node(pk);
      if (par.ok && par.ps->at.count(k.back())) {
        const Op& op = par.ps->ops[par.ps->at.at(k.back())];
        QPDFObjectHandle xd = par.res.getKey("/XObject");
        QPDFObjectHandle xo = op.op == "Do" && xd.isDictionary() ? xd.getKey(op.name) : QPDFObjectHandle();
        if (xo.isStream() && nameIs(xo.getDict().getKey("/Subtype"), "/Form")) {
          n.stream = xo;
          n.og = xo.getObjGen();
          QPDFObjectHandle fr = xo.getDict().getKey("/Resources");
          n.res = fr.isDictionary() ? fr : par.res;
          auto& cached = formCache[n.og];
          if (!cached) cached = parseStreams(xo);
          n.ps = cached;
          n.layers = par.layers;
          propertyTitles(par.res, op.oc, n.layers);
          layerTitles(xo.getDict().getKey("/OC"), n.layers);
          n.ok = n.ps->ok;
          usesOf[n.og].insert(k);
        }
      }
    }
    return nodes[k] = n;
  }

  std::vector<std::string> leafLayers(const Key& k, bool& ok) {
    Key pk(k.begin(), k.end() - 1);
    const Node& n = node(pk);
    ok = n.ok && n.ps->at.count(k.back());
    if (!ok) return {};
    std::vector<std::string> out = n.layers;
    propertyTitles(n.res, n.ps->ops[n.ps->at.at(k.back())].oc, out);
    return out;
  }

  bool inLayer(const Key& k) {
    for (size_t depth = 1; depth < k.size(); ++depth) {
      Key pk(k.begin(), k.begin() + static_cast<long>(depth));
      const Node& n = node(pk);
      auto at = n.ok ? n.ps->at.find(k[depth]) : std::map<size_t, size_t>::iterator();
      if (!n.ok || at == n.ps->at.end()) return false;
      const Op& o = n.ps->ops[at->second];
      QPDFObjectHandle props = n.res.getKey("/Properties");
      for (const std::string& nm : o.oc) {
        if (props.isDictionary() && change.inLayer(props.getKey(nm))) return true;
      }
      QPDFObjectHandle xd = o.op == "Do" ? n.res.getKey("/XObject") : QPDFObjectHandle::newNull();
      QPDFObjectHandle xo = xd.isDictionary() ? xd.getKey(o.name) : QPDFObjectHandle::newNull();
      if (xo.isStream() && change.inLayer(xo.getDict().getKey("/OC"))) return true;
    }
    return false;
  }

  std::set<Key> signature(const Key& prefix) {
    std::set<Key> s;
    for (auto it = matched.lower_bound(prefix); it != matched.end() && std::equal(prefix.begin(), prefix.end(), it->begin()); ++it) {
      if (it->size() > prefix.size()) s.insert(Key(it->begin() + static_cast<long>(prefix.size()), it->end()));
    }
    return s;
  }

  bool allMatched(const Key& prefix) {
    for (auto it = known.lower_bound(prefix); it != known.end() && std::equal(prefix.begin(), prefix.end(), it->begin()); ++it) {
      if (!matched.count(*it)) return false;
    }
    return true;
  }

  void ensureProps(QPDFObjectHandle res) {
    QPDFObjectHandle props = res.getKey("/Properties");
    if (!props.isDictionary()) {
      props = QPDFObjectHandle::newDictionary();
      res.replaceKey("/Properties", props);
    }
    props.replaceKey(tag, ocg);
  }

  std::string stateName(QPDFObjectHandle res, QPDFObjectHandle dict) {
    std::string key = dict.unparse();
    std::string& nm = states[key];
    QPDFObjectHandle list = res.getKey("/ExtGState");
    if (!list.isDictionary()) {
      list = QPDFObjectHandle::newDictionary();
      res.replaceKey("/ExtGState", list);
    }
    if (nm.empty()) {
      QPDFObjectHandle ref = ctx.pdf.makeIndirectObject(dict);
      nm = "/KuraGS" + std::to_string(ref.getObjectID());
      madeStates[nm] = ref;
    }
    list.replaceKey(nm, madeStates[nm]);
    return nm;
  }
  std::map<std::string, QPDFObjectHandle> madeStates;

  bool dress(const Op& o, const Look& look, QPDFObjectHandle res, std::string& before, std::string& after, int part = 3) {
    bool text = showsText(o.op);
    if (change.state.isInitialized() && change.state.isDictionary() && !change.state.getKeys().empty()) {
      QPDFObjectHandle back = QPDFObjectHandle::newDictionary(), want = QPDFObjectHandle::newDictionary();
      back.replaceKey("/Type", QPDFObjectHandle::newName("/ExtGState"));
      want.replaceKey("/Type", QPDFObjectHandle::newName("/ExtGState"));
      bool any = false;
      for (const std::string& k : change.state.getKeys()) {
        if (part == 1 && k == "/OP" && change.state.hasKey("/op")) continue;
        auto it = look.gs.find(k);
        QPDFObjectHandle now = it == look.gs.end() ? initialState(k) : it->second;
        if (now.unparse() == change.state.getKey(k).unparse()) continue;
        if (part == 2 && k == "/op") {
          want.replaceKey(k, now);
          continue;
        }
        want.replaceKey(k, change.state.getKey(k));
        if (!now.isNull()) back.replaceKey(k, now);
        any = true;
      }
      if (any) {
        before += stateName(res, want) + " gs\n";
        after += stateName(res, back) + " gs\n";
      }
    }
    bool fills = text ? look.render % 4 == 0 || look.render % 4 == 2 : o.op != "S" && o.op != "s" && o.op != "sh";
    bool strokes = text ? look.render % 4 == 1 || look.render % 4 == 2
                        : o.op == "S" || o.op == "s" || o.op[0] == 'B' || o.op[0] == 'b';
    fills = fills && (part & 1);
    strokes = strokes && (part & 2);
    if (change.color.isInitialized() && !change.color.isNull() && o.op != "Do" && o.op != "EI" && o.op != "sh") {
      if ((fills && look.fillNamed && look.fillSpace.empty()) || (strokes && look.strokeNamed && look.strokeSpace.empty())) return false;
      std::string space = change.color.isName() ? change.color.getName() : "/KuraCS" + std::to_string(change.color.getObjectID());
      if (!change.color.isName()) {
        QPDFObjectHandle list = res.getKey("/ColorSpace");
        if (!list.isDictionary()) {
          list = QPDFObjectHandle::newDictionary();
          res.replaceKey("/ColorSpace", list);
        }
        list.replaceKey(space, change.color);
      }
      if (fills) {
        before += space + " cs " + change.tints + " scn\n";
        after += look.fillSpace + (look.fillSpace.empty() ? "" : " ") + look.fill + "\n";
      }
      if (strokes) {
        before += space + " CS " + change.tints + " SCN\n";
        after += look.strokeSpace + (look.strokeSpace.empty() ? "" : " ") + look.stroke + "\n";
      }
    }
    if (change.applyTransfer) {
      Transfer tr = transferOf(look);
      if (tr.empty()) return true;
      if (o.op == "sh" || o.op == "EI") return false;
      for (int k = 0; k < 2; ++k) {
        if (!(k ? strokes : fills)) continue;
        std::string mapped;
        if (!mapColor(tr, k ? look.strokeSpace : look.fillSpace, k ? look.stroke : look.fill, res, mapped)) return false;
        if (mapped.empty()) continue;
        const std::string& sp = k ? look.strokeSpace : look.fillSpace;
        before += mapped + "\n";
        after += sp + (sp.empty() ? "" : " ") + (k ? look.stroke : look.fill) + "\n";
      }
    }
    if (change.render >= 0 && text && look.render != change.render) {
      before += std::to_string(change.render) + " Tr\n";
      after += std::to_string(look.render) + " Tr\n";
    }
    return true;
  }

  using Transfer = std::vector<std::shared_ptr<PdfFunction>>;

  Transfer transferOf(const Look& look) {
    auto it = look.gs.find("/TR2");
    if (it == look.gs.end()) it = look.gs.find("/TR");
    if (it == look.gs.end()) return {};
    Transfer out;
    auto add = [&](QPDFObjectHandle f) {
      out.push_back(f.isName() || f.isNull() ? nullptr : std::shared_ptr<PdfFunction>(PdfFunction::load(f)));
    };
    QPDFObjectHandle v = it->second;
    if (v.isArray() && v.getArrayNItems() == 4) {
      for (int i = 0; i < 4; ++i) add(v.getArrayItem(i));
    } else {
      add(v);
      out.resize(4, out[0]);
    }
    if (std::none_of(out.begin(), out.end(), [](const auto& f) { return static_cast<bool>(f); })) return {};
    return out;
  }

  static double transferred(const Transfer& tr, int comps, int c, double v) {
    const auto& fn = tr[static_cast<size_t>(comps == 1 ? 3 : c)];
    if (!fn || fn->inputs() != 1 || fn->outputs() != 1) return v;
    double in = comps == 4 ? 1 - v : v, out = in;
    if (!fn->compute(&in, &out)) return v;
    return std::clamp(comps == 4 ? 1 - out : out, 0.0, 1.0);
  }

  static int processComps(QPDFObjectHandle cs) {
    if (cs.isName()) return nameIs(cs, "/DeviceGray") ? 1 : nameIs(cs, "/DeviceRGB") ? 3 : nameIs(cs, "/DeviceCMYK") ? 4 : 0;
    if (!cs.isArray() || cs.getArrayNItems() < 2 || !nameIs(cs.getArrayItem(0), "/ICCBased") || !cs.getArrayItem(1).isStream()) return 0;
    int n = static_cast<int>(numOf(cs.getArrayItem(1).getDict().getKey("/N"), 0));
    return n == 1 || n == 3 || n == 4 ? n : 0;
  }

  bool mapColor(const Transfer& tr, const std::string& space, const std::string& color, QPDFObjectHandle res, std::string& out) {
    std::string op = color.substr(color.find_last_of(" \t\r\n]") == std::string::npos ? 0 : color.find_last_of(" \t\r\n]") + 1);
    int comps = 0;
    if (space.empty()) {
      std::string l = lowerAscii(op);
      comps = l == "g" ? 1 : l == "rg" ? 3 : l == "k" ? 4 : 0;
      if (!comps) return false;
    } else {
      std::string name = space.substr(0, space.find_first_of(" \t\r\n", 1));
      QPDFObjectHandle list = res.getKey("/ColorSpace");
      QPDFObjectHandle cs = list.isDictionary() && list.hasKey(name) ? list.getKey(name) : QPDFObjectHandle::newName(name);
      comps = processComps(cs);
      if (!comps) return cs.isArray() && !nameIs(cs.getArrayItem(0), "/Pattern") && !nameIs(cs.getArrayItem(0), "/Indexed");
      if (color.empty()) return false;
    }
    QPDFObjectHandle args = QPDFObjectHandle::newArray();
    try {
      args = QPDFObjectHandle::parse("[" + color.substr(0, color.size() - op.size()) + "]");
    } catch (...) {
    }
    if (args.getArrayNItems() != comps) return false;
    for (int c = 0; c < comps; ++c) out += num(transferred(tr, comps, c, numOf(args.getArrayItem(c), 0))) + " ";
    out += op;
    return true;
  }

  std::map<std::string, QPDFObjectHandle> mappedImages;
  QPDFObjectHandle mapImage(const Transfer& tr, const Look& look, QPDFObjectHandle img) {
    QPDFObjectHandle d = img.getDict();
    auto it = look.gs.find("/TR2");
    if (it == look.gs.end()) it = look.gs.find("/TR");
    QPDFObjectHandle& made = mappedImages[img.unparse() + it->second.unparse()];
    if (made.isInitialized()) return made;
    RawImage raw = decodeImage(img);
    QPDFObjectHandle cs = d.getKey("/ColorSpace");
    if (cs.isArray() && cs.getArrayNItems() > 1 && nameIs(cs.getArrayItem(0), "/Indexed")) cs = cs.getArrayItem(1);
    if (!raw.ok || d.getKey("/Mask").isArray() || (!cs.isNull() && processComps(cs) != raw.comps)) return QPDFObjectHandle();
    if (raw.comps != 1 && raw.comps != 3 && raw.comps != 4) return QPDFObjectHandle();
    std::vector<unsigned char> table(static_cast<size_t>(raw.comps) * 256);
    for (int c = 0; c < raw.comps; ++c) {
      for (int v = 0; v < 256; ++v)
        table[static_cast<size_t>(c * 256 + v)] = static_cast<unsigned char>(std::lround(255 * transferred(tr, raw.comps, c, v / 255.0)));
    }
    for (size_t i = 0; i < raw.samples.size(); ++i)
      raw.samples[i] = static_cast<char>(table[i % static_cast<size_t>(raw.comps) * 256 + static_cast<unsigned char>(raw.samples[i])]);
    made = ctx.pdf.makeIndirectObject(QPDFObjectHandle::newStream(&ctx.pdf));
    made.replaceDict(d.shallowCopy());
    made.replaceStreamData(flateCompress(raw.samples), QPDFObjectHandle::newName("/FlateDecode"), QPDFObjectHandle::newNull());
    QPDFObjectHandle md = made.getDict();
    md.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(8));
    md.replaceKey("/ColorSpace", cs.isNull() ? QPDFObjectHandle::newName(raw.comps == 1 ? "/DeviceGray" : raw.comps == 3 ? "/DeviceRGB" : "/DeviceCMYK") : cs);
    for (const char* k : {"/Decode", "/SMaskInData"}) md.removeKey(k);
    return made;
  }

  bool keptShowFollows(const Node& n, size_t i, const std::function<bool(size_t)>& gone) {
    static const std::set<std::string> moves = {"Td", "TD", "Tm", "T*", "'", "\"", "ET", "BT"};
    for (size_t j = i + 1; j < n.ps->ops.size(); ++j) {
      const std::string& op = n.ps->ops[j].op;
      if (moves.count(op)) return false;
      if ((op == "Tj" || op == "TJ") && !gone(j)) return true;
    }
    return false;
  }

  std::string rewrite(const Key& prefix, const Node& n, bool& changed, const Look& before = Look(), Pass pass = kChange) {
    const std::vector<Op>& ops = n.ps->ops;
    std::set<size_t> wraps;
    std::map<size_t, std::string> renames;
    std::map<size_t, Key> inner;
    std::map<size_t, int> partOf;
    std::set<size_t> seenNext;
    bool removing = pass != kChange || change.what == ObjectChange::kRemove;
    for (auto it = matched.lower_bound(prefix); it != matched.end() && std::equal(prefix.begin(), prefix.end(), it->begin()); ++it) {
      if (it->size() <= prefix.size()) continue;
      size_t o = (*it)[prefix.size()];
      auto at = n.ps->at.find(o);
      if (at == n.ps->at.end() || !seenNext.insert(o).second) continue;
      Key child = prefix;
      child.push_back(o);
      if (it->size() == prefix.size() + 1 || (change.what != ObjectChange::kSet && allMatched(child))) {
        if (ops[at->second].op == "n" && change.what != ObjectChange::kLayer) continue;
        wraps.insert(at->second);
        auto part = parts.find(*it);
        if (it->size() == prefix.size() + 1 && part != parts.end()) partOf[at->second] = part->second;
      } else {
        inner[at->second] = child;
      }
    }
    auto goes = [&](size_t i) {
      if (!removing) return false;
      bool chosen = wraps.count(i) > 0;
      if (pass != kKeep) return chosen;
      return drawsObject(ops[i].op) && !chosen && !inner.count(i);
    };
    struct Edit {
      size_t at, cut;
      std::string text;
    };
    std::vector<Edit> edits;
    if (pass != kChange) {
      for (size_t i = 0; i < ops.size(); ++i) {
        if (ops[i].stray) edits.push_back({ops[i].start, ops[i].end - ops[i].start, ""});
        if (ops[i].op != "BDC" || ops[i].mate == SIZE_MAX) continue;
        bool numbered = ops[i].mcid;
        if (!numbered && !ops[i].name.empty()) {
          QPDFObjectHandle props = n.res.getKey("/Properties");
          QPDFObjectHandle p = props.isDictionary() ? props.getKey(ops[i].name) : QPDFObjectHandle::newNull();
          numbered = p.isDictionary() && p.hasKey("/MCID");
        }
        if (!numbered) continue;
        bool any = false, whole = true;
        for (size_t j = i + 1; j < ops[i].mate; ++j) {
          if (!drawsObject(ops[j].op)) continue;
          any = any || wraps.count(j);
          whole = whole && wraps.count(j);
        }
        whole = whole && any;
        if (whole == (pass == kKeep)) continue;
        edits.push_back({ops[i].start, ops[i].end - ops[i].start, ""});
        const Op& e = ops[ops[i].mate];
        edits.push_back({e.start, e.end - e.start, ""});
      }
    }
    std::vector<std::pair<Look, size_t>> saved;
    Look look = before;
    bool tracks = change.what == ObjectChange::kSet || removing;
    for (size_t i = 0; i < ops.size(); ++i) {
      const Op& o = ops[i];
      if (tracks) {
        if (o.op == "q") saved.push_back({look, i});
        if (o.op == "Q" && !saved.empty()) {
          look = saved.back().first;
          saved.pop_back();
        }
      }
      auto in = inner.find(i);
      if (in != inner.end()) {
        const Key& child = in->second;
        const Node& cn = node(child);
        if (!cn.ok) continue;
        std::set<Key> sig = signature(child);
        bool inPlace = pass != kKeep && !foreign.count(cn.og);
        for (const Key& use : usesOf[cn.og]) {
          if (inPlace && signature(use) != sig) inPlace = false;
        }
        if (inPlace) {
          if (edited.insert(cn.og).second) {
            bool ch = false;
            std::string data = rewrite(child, cn, ch, look, pass);
            if (ch) {
              QPDFObjectHandle st = cn.stream;
              st.replaceStreamData(data, QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull());
            }
          }
          continue;
        }
        QPDFObjectHandle& copy = copies[{cn.og, sig, pass}];
        if (!copy.isInitialized()) {
          bool ch = false;
          std::string data = rewrite(child, cn, ch, look, pass);
          copy = ctx.pdf.makeIndirectObject(QPDFObjectHandle::newStream(&ctx.pdf));
          copy.replaceDict(cn.stream.getDict().shallowCopy());
          copy.replaceStreamData(data, QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull());
        }
        std::string nm = "/KuraFx" + std::to_string(copy.getObjectID());
        QPDFObjectHandle xd = n.res.getKey("/XObject");
        if (!xd.isDictionary()) continue;
        xd.replaceKey(nm, copy);
        renames[i] = nm;
        edits.push_back({o.nameOff, o.nameLen, nm});
        continue;
      }
      if (goes(i)) {
        std::string text;
        if (paintsPath(o.op)) {
          if (o.clips) {
            edits.push_back({o.opOff, o.end - o.opOff, "n"});
            continue;
          }
        } else if (showsText(o.op)) {
          QPDFObjectHandle args = operandsOf(*n.ps, o);
          Look at = look;
          at.follow(*n.ps, o, n.res);
          if (o.op == "\"" ) text = num(at.wordSpace) + " Tw " + num(at.charSpace) + " Tc ";
          if (o.op == "'" || o.op == "\"") text += "T*";
          bool clipText = look.render >= 4;
          if (clipText || keptShowFollows(n, i, goes)) {
            const Widths& w = widths(look.font);
            double back = 0;
            if (!clipText && advanceOf(w, at, args, back)) {
              text += " [" + num(back) + "] TJ";
            } else if (args.getArrayNItems() > 0) {
              QPDFObjectHandle shown = args.getArrayItem(args.getArrayNItems() - 1);
              text += " " + std::to_string(clipText ? 7 : 3) + " Tr " + shown.unparse() + (shown.isArray() ? " TJ " : " Tj ") +
                      std::to_string(look.render) + " Tr";
            }
          }
        }
        edits.push_back({o.start, o.end - o.start, text});
      } else if (wraps.count(i) && pass == kChange) {
        if (change.what == ObjectChange::kLayer) {
          edits.push_back({o.start, 0, "\n/OC " + tag + " BDC\n"});
          edits.push_back({o.end, 0, "\nEMC\n"});
        } else {
          std::string lead, tail;
          if (change.applyTransfer && o.op == "Do") {
            Transfer tr = transferOf(look);
            QPDFObjectHandle xd = n.res.getKey("/XObject");
            QPDFObjectHandle img = xd.isDictionary() ? xd.getKey(o.name) : QPDFObjectHandle::newNull();
            if (tr.empty() || !img.isStream() || !nameIs(img.getDict().getKey("/Subtype"), "/Image")) {
              ++untouched;
            } else {
              QPDFObjectHandle now = mapImage(tr, look, img);
              if (now.isInitialized()) {
                std::string nm = "/KuraIm" + std::to_string(now.getObjectID());
                xd.replaceKey(nm, now);
                edits.push_back({o.nameOff, o.nameLen, nm});
              } else {
                ++skipped;
              }
            }
          } else if (!dress(o, look, n.res, lead, tail, partOf.count(i) ? partOf[i] : 3)) {
            ++skipped;
          } else if (!lead.empty()) {
            edits.push_back({o.start, 0, "\n" + lead});
            edits.push_back({o.end, 0, "\n" + tail});
          } else {
            ++untouched;
          }
        }
      }
      if (tracks) look.follow(*n.ps, o, n.res);
    }
    changed = !edits.empty();
    if (!changed) return n.ps->data;
    if (change.what == ObjectChange::kLayer && !wraps.empty()) ensureProps(n.res);
    std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) {
      return a.at != b.at ? a.at < b.at : a.cut < b.cut;
    });
    std::string out;
    size_t pos = 0;
    for (const Edit& e : edits) {
      if (e.at < pos) continue;
      out.append(n.ps->data, pos, e.at - pos);
      out += e.text;
      pos = e.at + e.cut;
    }
    if (pos < n.ps->data.size()) out.append(n.ps->data, pos, std::string::npos);
    if (pass != kChange) {
      for (size_t i = 0; i < n.ps->open; ++i) out += "\nQ";
    }
    return out;
  }

  static std::string num(double v) {
    std::string s = fmtFixed(v, 4);
    while (s.find('.') != std::string::npos && (s.back() == '0' || s.back() == '.')) {
      bool dot = s.back() == '.';
      s.pop_back();
      if (dot) break;
    }
    return s == "-0" || s.empty() ? "0" : s;
  }

  const Widths& widths(QPDFObjectHandle font) {
    static const Widths none;
    if (!font.isInitialized() || !font.isDictionary()) return none;
    if (!font.isIndirect()) {
      loose.push_back(std::make_unique<Widths>(widthsOf(font)));
      return *loose.back();
    }
    auto it = fontWidths.find(font.getObjGen());
    if (it == fontWidths.end()) it = fontWidths.emplace(font.getObjGen(), widthsOf(font)).first;
    return it->second;
  }
  std::vector<std::unique_ptr<Widths>> loose;
};

bool ruleMatches(const PfRule& rule, const std::vector<const PfCondition*>& conds,
                 const std::function<bool(const PfAtom&)>& atom) {
  bool combined = rule.logic != 1;
  for (const PfCondition* c : conds) {
    bool cr = true;
    for (const PfAtom& a : c->atoms) {
      if (!atom(a)) {
        cr = false;
        break;
      }
    }
    combined = rule.logic == 1 ? (combined || cr) : (combined && cr);
    if (combined == (rule.logic == 1)) break;
  }
  return combined;
}
}

namespace {
struct RuleSet {
  PfProfile prof;
  std::vector<std::pair<const PfRule*, std::vector<const PfCondition*>>> rules;
};

bool loadRules(Ctx& ctx, const std::vector<std::string>& ruleIds, RuleSet& rs, Events& ev) {
  if (!ruleIds.empty()) parseKuraJson(ctx.opt.preflightProfile, rs.prof);
  for (const PfRule& r : rs.prof.rules) {
    if (std::find(ruleIds.begin(), ruleIds.end(), r.id) == ruleIds.end()) continue;
    std::vector<const PfCondition*> cs;
    for (const std::string& cid : r.condIds) {
      auto it = rs.prof.conds.find(cid);
      if (it != rs.prof.conds.end()) cs.push_back(&it->second);
    }
    rs.rules.push_back({&r, cs});
  }
  if (rs.rules.empty() && !ruleIds.empty()) return false;
  ev.trackSrc = true;
  ev.prof = &rs.prof;
  loadProfileShapes(rs.prof, ev);
  try {
    gatherDocumentFacts(ctx, ev);
    gatherPageFacts(ctx, ev);
    gatherResourceFacts(ctx, rs.prof, ev);
  } catch (...) {
    return false;
  }
  return true;
}

template <class E>
bool eventHits(const RuleSet& rs, const Events& ev, const E& e, Domain kind, const std::vector<std::string>* layers,
               bool& supported) {
  const PageFacts* pf = pageFor(ev, e.page);
  for (auto& [rule, conds] : rs.rules) {
    if (rule->scope >= 2 && e.bbox.valid && pf) {
      Box area = rule->scope == 2 ? (pf->trim.valid ? pf->trim : pf->media)
                                  : (pf->bleed.valid ? pf->bleed : pf->trim.valid ? pf->trim : pf->media);
      if (area.valid && !boxesIntersect(area, e.bbox)) continue;
    }
    bool hit = ruleMatches(*rule, conds, [&](const PfAtom& a) {
      if (layers && a.token == "layer.membership") return compare(Value(*layers), a) > 0;
      Domain d = domainOf(a);
      if ((d == Domain::kPaint || d == Domain::kText || d == Domain::kImage || d == Domain::kAnnot ||
           d == Domain::kFont) && d != kind && !(kind == Domain::kText && d == Domain::kFont)) {
        return false;
      }
      return evalCheck(a, subjectFor(kind, &e, e.page, ev), ev, supported) > 0;
    });
    if (hit) return true;
  }
  return false;
}
}

int changeObjectsByRules(Ctx& ctx, std::vector<QPDFPageObjectHelper>& pages, const std::vector<std::string>& ruleIds,
                         const ObjectChange& change, int& unmovable) {
  unmovable = 0;
  RuleSet rs;
  Events ev;
  if (ruleIds.empty() && !change.all && !change.inLayer && !change.lies) return -1;
  if (!loadRules(ctx, ruleIds, rs, ev)) return -1;
  Layering L(ctx, change);
  L.foreign = ev.foreignForms;
  std::map<QPDFObjGen, size_t> pageNo;
  for (size_t i = 0; i < L.all.size(); ++i) pageNo[L.all[i].getObjectHandle().getObjGen()] = i + 1;
  std::set<size_t> targets;
  for (auto& ph : pages) {
    auto it = pageNo.find(ph.getObjectHandle().getObjGen());
    if (it != pageNo.end()) targets.insert(it->second);
  }
  bool supported = true;
  auto consider = [&](const auto& e, Domain kind) {
    if (e.src.empty() || e.page < 1) return;
    Key k{static_cast<size_t>(e.page)};
    k.insert(k.end(), e.src.begin(), e.src.end());
    bool valid = std::find(k.begin(), k.end(), SIZE_MAX) == k.end();
    bool layerOk = false;
    std::vector<std::string> layers = valid ? L.leafLayers(k, layerOk) : std::vector<std::string>();
    if (valid && layerOk) L.known.insert(k);
    if (!targets.count(static_cast<size_t>(e.page))) return;
    bool hit = change.lies ? e.bbox.valid && change.lies(e.page, e.bbox) : change.inLayer ? valid && layerOk && L.inLayer(k) : change.all || eventHits(rs, ev, e, kind, &layers, supported);
    if (!hit) return;
    if (valid && layerOk) {
      L.matched.insert(k);
      if constexpr (std::is_same_v<std::decay_t<decltype(e)>, PaintEvent>) L.parts[k] |= e.stroke ? 2 : 1;
    } else {
      ++unmovable;
    }
  };
  for (const PaintEvent& e : ev.paints) consider(e, Domain::kPaint);
  for (const TextEvent& e : ev.texts) consider(e, Domain::kText);
  for (const ImageEvent& e : ev.images) consider(e, Domain::kImage);
  if (!supported) return -1;
  for (size_t p : targets) {
    Key pk{p};
    const Node& n = L.node(pk);
    if (!n.ok) continue;
    bool changed = false;
    std::string data;
    if (change.what == ObjectChange::kFront || change.what == ObjectChange::kBack) {
      auto first = L.matched.lower_bound(pk);
      if (first == L.matched.end() || first->front() != p) continue;
      bool a = false, b = false;
      std::string moved = "q\n" + L.rewrite(pk, n, a, Look(), Layering::kKeep) + "\nQ\n";
      std::string rest = "q\n" + L.rewrite(pk, n, b, Look(), Layering::kDrop) + "\nQ\n";
      data = change.what == ObjectChange::kFront ? rest + moved : moved + rest;
      changed = true;
    } else {
      data = L.rewrite(pk, n, changed);
    }
    QPDFObjectHandle pg = n.stream;
    if (changed) pg.replaceKey("/Contents", ctx.pdf.makeIndirectObject(QPDFObjectHandle::newStream(&ctx.pdf, data)));
  }
  unmovable += L.skipped;
  return std::max(0, static_cast<int>(L.matched.size()) - L.skipped - L.untouched);
}

int layerObjectsByRules(Ctx& ctx, std::vector<QPDFPageObjectHelper>& pages, const std::vector<std::string>& ruleIds,
                        QPDFObjectHandle ocg, int& unmovable) {
  ObjectChange change;
  change.layer = ocg;
  return changeObjectsByRules(ctx, pages, ruleIds, change, unmovable);
}

bool objectBoxesByRules(Ctx& ctx, const std::vector<std::string>& ruleIds, std::map<int, std::vector<Box>>& out) {
  RuleSet rs;
  Events ev;
  if (!loadRules(ctx, ruleIds, rs, ev)) return false;
  bool supported = true;
  auto consider = [&](const auto& e, Domain kind) {
    if (e.page < 1 || !e.bbox.valid) return;
    if (!ruleIds.empty()) {
      if (eventHits(rs, ev, e, kind, nullptr, supported)) out[e.page].push_back(e.bbox);
      return;
    }
    Box b = e.bbox;
    if constexpr (std::is_same_v<std::decay_t<decltype(e)>, PaintEvent>) {
      if (e.noPaint) return;
      double half = e.stroke ? e.width / 2 : 0;
      b.x0 -= half;
      b.y0 -= half;
      b.x1 += half;
      b.y1 += half;
    }
    if (e.clip.valid) {
      b.x0 = std::max(b.x0, e.clip.x0);
      b.y0 = std::max(b.y0, e.clip.y0);
      b.x1 = std::min(b.x1, e.clip.x1);
      b.y1 = std::min(b.y1, e.clip.y1);
      if (b.x0 > b.x1 || b.y0 > b.y1) return;
    }
    out[e.page].push_back(b);
  };
  for (const PaintEvent& e : ev.paints) consider(e, Domain::kPaint);
  for (const TextEvent& e : ev.texts) consider(e, Domain::kText);
  for (const ImageEvent& e : ev.images) consider(e, Domain::kImage);
  return supported;
}
}
