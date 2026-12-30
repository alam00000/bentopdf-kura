#include "fixup.hh"

#include <qpdf/Pl_Buffer.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFTokenizer.hh>

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <regex>
#include <sstream>

#include "images.hh"
#include "objlayer.hh"
#include "passes.hh"
#include "pdffunc.hh"
#include "profile_eval.hh"
#include "profile_events.hh"
#include "util.hh"
#include "xmpedit.hh"

namespace pdfa {
void gatherDocumentFacts(Ctx& ctx, Events& ev);
void gatherPageFacts(Ctx& ctx, Events& ev);

namespace {
using Obj = QPDFObjectHandle;

std::string countOf(int n, const std::string& one, const std::string& many) {
  return std::to_string(n) + " " + (n == 1 ? one : many);
}

void eachDict(Obj top, const std::function<void(Obj)>& fn, int depth = 0) {
  if (depth > 64) return;
  if (top.isStream()) return eachDict(top.getDict(), fn, depth + 1);
  if (top.isDictionary()) {
    fn(top);
    for (const std::string& k : top.getKeys()) {
      Obj v = top.getKey(k);
      if (!v.isIndirect() && (v.isDictionary() || v.isArray())) eachDict(v, fn, depth + 1);
    }
  } else if (top.isArray()) {
    for (int i = 0; i < top.getArrayNItems(); ++i) {
      Obj v = top.getArrayItem(i);
      if (!v.isIndirect() && (v.isDictionary() || v.isArray())) eachDict(v, fn, depth + 1);
    }
  }
}

void eachDictIn(Ctx& ctx, const std::function<void(Obj)>& fn) {
  for (Obj o : scopeObjects(ctx)) eachDict(o, fn);
}

int dropKey(Ctx& ctx, const std::string& key, const std::function<bool(Obj)>& where = nullptr) {
  int n = 0;
  eachDictIn(ctx, [&](Obj d) {
    if (!d.hasKey(key) || (where && !where(d))) return;
    d.removeKey(key);
    ++n;
  });
  return n;
}

}

int dropAnnots(Ctx& ctx, std::vector<QPDFPageObjectHelper>& pages, const std::function<bool(Obj)>& gone) {
  int n = 0;
  std::set<QPDFObjGen> dead;
  for (auto& ph : pages) {
    Obj page = ph.getObjectHandle(), annots = page.getKey("/Annots");
    for (int i = annots.isArray() ? annots.getArrayNItems() - 1 : -1; i >= 0; --i) {
      Obj a = annots.getArrayItem(i);
      if (!a.isDictionary() || !gone(a)) continue;
      if (a.isIndirect()) dead.insert(a.getObjGen());
      annots.eraseItem(i);
      ++n;
    }
    if (annots.isArray() && annots.getArrayNItems() == 0) page.removeKey("/Annots");
  }
  if (dead.empty()) return n;
  if (ctx.pdf.getRoot().hasKey("/StructTreeRoot")) {
    auto lost = [&](Obj k) {
      return k.isDictionary() && nameIs(k.getKey("/Type"), "/OBJR") && k.getKey("/Obj").isIndirect() && dead.count(k.getKey("/Obj").getObjGen());
    };
    for (Obj o : ctx.pdf.getAllObjects()) {
      if (!o.isDictionary() || !o.hasKey("/S") || !o.hasKey("/K")) continue;
      Obj k = o.getKey("/K");
      if (lost(k)) o.removeKey("/K");
      for (int i = k.isArray() ? k.getArrayNItems() - 1 : -1; i >= 0; --i) {
        if (lost(k.getArrayItem(i))) k.eraseItem(i);
      }
    }
  }
  for (auto& ph : pages) {
    Obj annots = ph.getObjectHandle().getKey("/Annots");
    for (int i = annots.isArray() ? annots.getArrayNItems() - 1 : -1; i >= 0; --i) {
      Obj a = annots.getArrayItem(i);
      Obj parent = a.isDictionary() && nameIs(a.getKey("/Subtype"), "/Popup") ? a.getKey("/Parent") : Obj::newNull();
      if (parent.isIndirect() && dead.count(parent.getObjGen())) annots.eraseItem(i);
      else if (a.isDictionary() && a.getKey("/Popup").isIndirect() && dead.count(a.getKey("/Popup").getObjGen())) a.removeKey("/Popup");
    }
  }
  std::function<void(Obj, int)> prune = [&](Obj arr, int depth) {
    for (int i = arr.isArray() && depth < 64 ? arr.getArrayNItems() - 1 : -1; i >= 0; --i) {
      Obj f = arr.getArrayItem(i);
      if (f.isIndirect() && dead.count(f.getObjGen())) {
        arr.eraseItem(i);
      } else if (f.isDictionary() && f.getKey("/Kids").isArray()) {
        prune(f.getKey("/Kids"), depth + 1);
        if (f.getKey("/Kids").getArrayNItems() == 0) arr.eraseItem(i);
      }
    }
  };
  Obj root = ctx.pdf.getRoot(), acro = root.getKey("/AcroForm");
  if (acro.isDictionary()) {
    prune(acro.getKey("/Fields"), 0);
    Obj fields = acro.getKey("/Fields");
    if (acro.getKey("/XFA").isNull() && (!fields.isArray() || fields.getArrayNItems() == 0)) root.removeKey("/AcroForm");
  }
  return n;
}

namespace {
using ActionTest = std::function<bool(const std::string&, Obj)>;

Obj prunedAction(Obj a, const ActionTest& gone, int& n, int depth = 0) {
  if (depth > 64) return Obj::newNull();
  if (a.isArray()) {
    if (depth == 0) return a;
    Obj out = Obj::newArray();
    for (int i = 0; i < a.getArrayNItems(); ++i) {
      Obj k = prunedAction(a.getArrayItem(i), gone, n, depth + 1);
      if (!k.isNull()) out.appendItem(k);
    }
    return out.getArrayNItems() == 0 ? Obj::newNull() : out;
  }
  if (!a.isDictionary()) return a;
  Obj next = a.getKey("/Next");
  Obj rest = next.isNull() ? next : prunedAction(next, gone, n, depth + 1);
  std::string kind = nameOf(a.getKey("/S"));
  if (gone(kind.empty() ? kind : kind.substr(1), a)) {
    ++n;
    if (rest.isArray() && depth == 0) {
      Obj first = rest.getArrayItem(0);
      rest.eraseItem(0);
      if (rest.getArrayNItems() && first.isDictionary() && !first.hasKey("/Next")) first.replaceKey("/Next", rest);
      return first;
    }
    return rest;
  }
  if (next.isNull()) return a;
  if (rest.isNull()) a.removeKey("/Next");
  else a.replaceKey("/Next", rest);
  return a;
}

int dropActions(Ctx& ctx, const ActionTest& gone) {
  int n = 0;
  eachDictIn(ctx, [&](Obj d) {
    for (const char* k : {"/A", "/PA", "/OpenAction"}) {
      Obj a = d.getKey(k);
      if (!a.isDictionary() || !a.getKey("/S").isName()) continue;
      int before = n;
      Obj left = prunedAction(a, gone, n);
      if (n == before) continue;
      if (left.isNull()) d.removeKey(k);
      else d.replaceKey(k, left);
    }
    Obj aa = d.getKey("/AA");
    if (!aa.isDictionary()) return;
    for (const std::string& k : aa.getKeys()) {
      Obj a = aa.getKey(k);
      if (!a.isDictionary()) continue;
      int before = n;
      Obj left = prunedAction(a, gone, n);
      if (n == before) continue;
      if (left.isNull()) aa.removeKey(k);
      else aa.replaceKey(k, left);
    }
    if (aa.getKeys().empty()) d.removeKey("/AA");
  });
  return n;
}

void dropName(QPDF& pdf, const std::string& key, int& n) {
  Obj names = pdf.getRoot().getKey("/Names");
  if (!names.isDictionary() || !names.hasKey(key)) return;
  names.removeKey(key);
  if (names.getKeys().empty()) pdf.getRoot().removeKey("/Names");
  ++n;
}

class ContentFilter : public Obj::TokenFilter {
 public:
  using MarkTest = std::function<bool(const std::string& tag, const std::string& name, Obj dict)>;
  ContentFilter(const MarkTest& mark, const std::set<std::string>& ops) : mark_(mark), ops_(ops) {}
  bool changed = false;
  std::set<std::string> spare;
  std::string instead;

  void handleToken(QPDFTokenizer::Token const& t) override {
    held_.push_back(t);
    if (t.getType() != QPDFTokenizer::tt_word) return;
    const std::string op = t.getValue();
    bool drop = ops_.count(op) > 0;
    for (auto& h : held_) drop = drop && !(h.getType() == QPDFTokenizer::tt_name && spare.count(h.getValue()));
    if (op == "BMC" || op == "BDC") {
      drop = mark_ && marked(op == "BDC");
      dropped_.push_back(drop);
    } else if (op == "EMC" && !dropped_.empty()) {
      drop = dropped_.back();
      dropped_.pop_back();
    }
    if (drop) changed = true;
    else for (auto& h : held_) writeToken(h);
    if (drop) write("\n" + (ops_.count(op) ? instead : std::string()));
    held_.clear();
  }
  void handleEOF() override {
    for (auto& h : held_) writeToken(h);
    held_.clear();
  }

 private:
  bool marked(bool props) {
    std::string tag, name, raw;
    for (size_t i = 0; i + 1 < held_.size(); ++i) {
      auto type = held_[i].getType();
      if (type == QPDFTokenizer::tt_comment) continue;
      if (tag.empty()) {
        if (type == QPDFTokenizer::tt_name) tag = held_[i].getValue();
        continue;
      }
      raw += held_[i].getRawValue();
      if (name.empty() && type == QPDFTokenizer::tt_name && raw.find("<<") == std::string::npos) name = held_[i].getValue();
    }
    Obj dict = Obj::newNull();
    if (props && raw.find("<<") != std::string::npos) {
      try {
        dict = Obj::parse(raw);
      } catch (...) {
      }
      name.clear();
    }
    return mark_(tag, name, dict);
  }
  MarkTest mark_;
  std::set<std::string> ops_;
  std::vector<QPDFTokenizer::Token> held_;
  std::vector<bool> dropped_;
};

int filterContent(Ctx& ctx, std::vector<QPDFPageObjectHelper>& pages,
                  const std::function<bool(const std::string&, Obj)>& mark, const std::set<std::string>& ops,
                  const std::set<std::string>& spare = {}, const std::string& instead = "") {
  int n = 0;
  auto run = [&](QPDFPageObjectHelper ph, Obj res) {
    ContentFilter::MarkTest test;
    if (mark) {
      test = [&](const std::string& tag, const std::string& name, Obj dict) {
        Obj props = res.isDictionary() ? res.getKey("/Properties") : Obj::newNull();
        if (!name.empty() && props.isDictionary()) dict = props.getKey(name);
        return mark(tag, dict);
      };
    }
    ContentFilter filter(test, ops);
    filter.spare = spare;
    filter.instead = instead;
    Pl_Buffer sink("content");
    try {
      ph.filterContents(&filter, &sink);
    } catch (...) {
      ctx.scanIncomplete("a content stream");
      return;
    }
    if (!filter.changed) return;
    Obj holder = ph.getObjectHandle();
    if (holder.isStream()) holder.replaceStreamData(sink.getString(), Obj::newNull(), Obj::newNull());
    else holder.replaceKey("/Contents", ctx.pdf.makeIndirectObject(Obj::newStream(&ctx.pdf, sink.getString())));
    ++n;
  };
  for (auto& ph : pages) run(ph, ph.getAttribute("/Resources", false));
  for (Obj o : ctx.pdf.getAllObjects()) {
    if (o.isStream() && nameIs(o.getDict().getKey("/Subtype"), "/Form") && !o.getDict().hasKey("/PS"))
      run(QPDFPageObjectHelper(o), o.getDict().getKey("/Resources"));
  }
  return n;
}
}

int setRenderingIntent(const FixupCtx& f, const std::vector<QPDFObjectHandle>& states, const std::string& intent, bool onlyUnknown) {
  static const std::set<std::string> known = {"/Perceptual", "/RelativeColorimetric", "/Saturation", "/AbsoluteColorimetric"};
  Obj want = Obj::newName("/" + intent);
  auto wrong = [&](Obj v) { return onlyUnknown ? v.isName() && !known.count(v.getName()) : !nameIs(v, want.getName().c_str()); };
  int n = filterContent(f.ctx, f.pages, nullptr, {"ri"}, onlyUnknown ? known : std::set<std::string>{want.getName()}, want.getName() + " ri\n");
  for (Obj g : states) {
    if (!g.hasKey("/RI") || !wrong(g.getKey("/RI"))) continue;
    g.replaceKey("/RI", want);
    ++n;
  }
  eachDictIn(f.ctx, [&](Obj d) {
    if (!nameIs(d.getKey("/Subtype"), "/Image") || !wrong(d.getKey("/Intent"))) return;
    d.replaceKey("/Intent", want);
    ++n;
  });
  if (onlyUnknown || intent == "RelativeColorimetric") return n;
  for (auto& ph : f.pages) ph.addPageContents(Obj::newStream(&f.ctx.pdf, want.getName() + " ri\n"), true);
  return n + static_cast<int>(f.pages.size());
}

namespace {

struct Targets {
  std::map<std::string, Obj> names;
  std::set<QPDFObjGen> pages;

  explicit Targets(QPDF& pdf) {
    for (auto& ph : QPDFPageDocumentHelper(pdf).getAllPages()) pages.insert(ph.getObjectHandle().getObjGen());
    Obj old = pdf.getRoot().getKey("/Dests");
    if (old.isDictionary()) {
      for (const std::string& k : old.getKeys()) names[k] = old.getKey(k);
    }
    Obj tree = pdf.getRoot().getKey("/Names");
    if (tree.isDictionary()) read(tree.getKey("/Dests"));
  }

  bool valid(Obj dest) const {
    if (dest.isDictionary()) dest = dest.getKey("/D");
    if (dest.isName() || dest.isString()) {
      auto it = names.find(dest.isName() ? dest.getName() : dest.getStringValue());
      if (it == names.end()) return false;
      dest = it->second.isDictionary() ? it->second.getKey("/D") : it->second;
    }
    if (!dest.isArray() || dest.getArrayNItems() == 0) return false;
    Obj page = dest.getArrayItem(0);
    if (page.isInteger()) return page.getIntValue() >= 0 && page.getIntValue() < static_cast<long long>(pages.size());
    return page.isIndirect() && pages.count(page.getObjGen()) > 0;
  }

  bool dead(Obj holder) const {
    Obj a = holder.getKey("/A");
    if (holder.hasKey("/Dest")) return !valid(holder.getKey("/Dest"));
    if (a.isDictionary() && nameIs(a.getKey("/S"), "/GoTo")) return !valid(a.getKey("/D"));
    return false;
  }

 private:
  void read(Obj node, int depth = 0) {
    if (!node.isDictionary() || depth > 64 || (node.isIndirect() && !seen_.insert(node.getObjGen()).second)) return;
    Obj list = node.getKey("/Names"), kids = node.getKey("/Kids");
    for (int i = 0; list.isArray() && i + 1 < list.getArrayNItems(); i += 2) {
      if (list.getArrayItem(i).isString()) names[list.getArrayItem(i).getStringValue()] = list.getArrayItem(i + 1);
    }
    for (int i = 0; kids.isArray() && i < kids.getArrayNItems(); ++i) read(kids.getArrayItem(i), depth + 1);
  }
  std::set<QPDFObjGen> seen_;
};

int dropDeadBookmarks(QPDF& pdf) {
  Obj top = pdf.getRoot().getKey("/Outlines");
  if (!top.isDictionary()) return 0;
  Targets to(pdf);
  int n = 0;
  std::set<QPDFObjGen> seen;
  std::function<int(Obj, int)> tidy = [&](Obj parent, int depth) {
    std::vector<Obj> keep;
    int shown = 0;
    for (Obj k = parent.getKey("/First"); k.isDictionary() && depth < 64; k = k.getKey("/Next")) {
      if (k.isIndirect() && !seen.insert(k.getObjGen()).second) break;
      int inner = tidy(k, depth + 1);
      if (to.dead(k)) {
        ++n;
        if (!k.hasKey("/First")) continue;
        k.removeKey("/Dest");
        k.removeKey("/A");
      }
      keep.push_back(k);
      shown += 1 + (numOf(k.getKey("/Count"), 0) > 0 ? inner : 0);
    }
    if (keep.empty()) {
      for (const char* key : {"/First", "/Last", "/Count"}) parent.removeKey(key);
      return 0;
    }
    for (size_t i = 0; i < keep.size(); ++i) {
      if (i) keep[i].replaceKey("/Prev", keep[i - 1]);
      else keep[i].removeKey("/Prev");
      if (i + 1 < keep.size()) keep[i].replaceKey("/Next", keep[i + 1]);
      else keep[i].removeKey("/Next");
    }
    parent.replaceKey("/First", keep.front());
    parent.replaceKey("/Last", keep.back());
    double was = numOf(parent.getKey("/Count"), depth == 0 ? 1 : -1);
    parent.replaceKey("/Count", Obj::newInteger(was < 0 ? -shown : shown));
    return shown;
  };
  tidy(top, 0);
  if (!top.hasKey("/First")) pdf.getRoot().removeKey("/Outlines");
  return n;
}

int dropDeadLinks(Ctx& ctx) {
  Targets to(ctx.pdf);
  std::vector<QPDFPageObjectHelper> pages = QPDFPageDocumentHelper(ctx.pdf).getAllPages();
  return dropAnnots(ctx, pages, [&](Obj a) { return nameIs(a.getKey("/Subtype"), "/Link") && to.dead(a); });
}

int dropUnusedTargets(QPDF& pdf) {
  std::set<std::string> used;
  auto use = [&](Obj d) {
    if (d.isName()) used.insert(d.getName());
    if (d.isString()) used.insert(d.getStringValue());
  };
  for (Obj o : pdf.getAllObjects()) eachDict(o, [&](Obj d) {
    if (d.hasKey("/Dest")) use(d.getKey("/Dest"));
    if (nameIs(d.getKey("/S"), "/GoTo")) use(d.getKey("/D"));
    if (d.hasKey("/OpenAction")) use(d.getKey("/OpenAction"));
  });
  Obj root = pdf.getRoot(), old = root.getKey("/Dests");
  int n = 0;
  if (old.isDictionary()) {
    for (const std::string& k : old.getKeys()) {
      if (used.count(k)) continue;
      old.removeKey(k);
      ++n;
    }
    if (old.getKeys().empty()) root.removeKey("/Dests");
  }
  Obj names = root.getKey("/Names");
  if (!names.isDictionary() || !names.getKey("/Dests").isDictionary()) return n;
  Targets all(pdf);
  Obj list = Obj::newArray();
  int kept = 0, before = 0;
  for (const auto& [k, v] : all.names) {
    if (old.isDictionary() && old.hasKey(k)) continue;
    ++before;
    if (!used.count(k)) continue;
    list.appendItem(Obj::newString(k));
    list.appendItem(v);
    ++kept;
  }
  if (before == kept) return n;
  if (kept) {
    Obj tree = Obj::newDictionary();
    tree.replaceKey("/Names", list);
    names.replaceKey("/Dests", pdf.makeIndirectObject(tree));
  } else {
    dropName(pdf, "/Dests", before);
    --before;
  }
  return n + before - kept;
}

int dropStructure(Ctx& ctx, std::vector<QPDFPageObjectHelper>& pages) {
  Obj root = ctx.pdf.getRoot();
  int n = root.hasKey("/StructTreeRoot") ? 1 : 0;
  root.removeKey("/StructTreeRoot");
  root.removeKey("/MarkInfo");
  for (const char* k : {"/StructParents", "/StructParent"}) n += dropKey(ctx, k);
  for (auto& ph : pages) {
    Obj p = ph.getObjectHandle();
    if (nameIs(p.getKey("/Tabs"), "/S")) p.removeKey("/Tabs");
  }
  return n + filterContent(ctx, pages, [](const std::string& tag, Obj d) {
    return tag == "/Artifact" || (d.isDictionary() && d.hasKey("/MCID"));
  }, {});
}

bool standardType(const std::string& t) {
  static const std::set<std::string> k = {
      "/Document", "/Part", "/Art", "/Sect", "/Div", "/BlockQuote", "/Caption", "/TOC", "/TOCI", "/Index", "/NonStruct",
      "/Private", "/P", "/H", "/H1", "/H2", "/H3", "/H4", "/H5", "/H6", "/L", "/LI", "/Lbl", "/LBody", "/Table", "/TR",
      "/TH", "/TD", "/THead", "/TBody", "/TFoot", "/Span", "/Quote", "/Note", "/Reference", "/BibEntry", "/Code", "/Link",
      "/Annot", "/Ruby", "/RB", "/RT", "/RP", "/Warichu", "/WT", "/WP", "/Figure", "/Formula", "/Form"};
  return k.count(t) > 0;
}

bool sameLayer(Obj d, const std::set<QPDFObjGen>& gone) {
  if (!d.isDictionary()) return false;
  if (d.isIndirect() && gone.count(d.getObjGen())) return true;
  if (!nameIs(d.getKey("/Type"), "/OCMD")) return false;
  Obj g = d.getKey("/OCGs");
  if (g.isDictionary()) return g.isIndirect() && gone.count(g.getObjGen()) > 0;
  bool any = false;
  for (int i = 0; g.isArray() && i < g.getArrayNItems(); ++i) {
    Obj x = g.getArrayItem(i);
    if (!x.isIndirect() || !gone.count(x.getObjGen())) return false;
    any = true;
  }
  return any;
}

int removeLayers(Ctx& ctx, std::vector<QPDFPageObjectHelper>& pages, const std::vector<Obj>& groups, bool withContent) {
  std::set<QPDFObjGen> gone;
  for (Obj g : groups) {
    if (!g.isIndirect()) continue;
    gone.insert(g.getObjGen());
  }
  int n = 0;
  if (withContent) {
    ObjectChange change;
    change.what = ObjectChange::kRemove;
    change.inLayer = [&](Obj d) { return sameLayer(d, gone); };
    int stuck = 0;
    n = std::max(0, changeObjectsByRules(ctx, pages, {}, change, stuck));
    dropAnnots(ctx, pages, [&](Obj a) { return sameLayer(a.getKey("/OC"), gone); });
  }
  filterContent(ctx, pages, [&](const std::string& tag, Obj d) { return tag == "/OC" && sameLayer(d, gone); }, {});
  dropKey(ctx, "/OC", [&](Obj d) { return sameLayer(d.getKey("/OC"), gone); });
  std::function<void(Obj, int)> prune = [&](Obj arr, int depth) {
    if (!arr.isArray() || depth > 32) return;
    for (int i = arr.getArrayNItems() - 1; i >= 0; --i) {
      Obj x = arr.getArrayItem(i);
      if (x.isIndirect() && gone.count(x.getObjGen())) {
        arr.eraseItem(i);
      } else if (x.isArray()) {
        prune(x, depth + 1);
        if (x.getArrayNItems() == 0) arr.eraseItem(i);
      }
    }
  };
  eachDictIn(ctx, [&](Obj d) {
    for (const char* k : {"/OCGs", "/ON", "/OFF", "/Order", "/RBGroups", "/Locked"}) prune(d.getKey(k), 0);
    Obj props = d.getKey("/Properties");
    if (!props.isDictionary()) return;
    for (const std::string& k : props.getKeys()) {
      if (sameLayer(props.getKey(k), gone)) props.removeKey(k);
    }
  });
  Obj ocp = ctx.pdf.getRoot().getKey("/OCProperties");
  if (ocp.isDictionary() && (!ocp.getKey("/OCGs").isArray() || ocp.getKey("/OCGs").getArrayNItems() == 0))
    ctx.pdf.getRoot().removeKey("/OCProperties");
  return n;
}

}

void flattenOptionalContent(Ctx& ctx, std::vector<QPDFPageObjectHelper>& pages, bool keepHidden, long long& droppedMarks, long long& droppedObjects) {
  Obj root = ctx.pdf.getRoot();
  if (!root.getKey("/OCProperties").isDictionary()) return;
  std::set<QPDFObjGen> hidden;
  if (!keepHidden) {
    hidden = hiddenLayers(ctx);
    ObjectChange change;
    change.what = ObjectChange::kRemove;
    change.inLayer = [&](Obj d) { return layerHides(d, hidden); };
    int stuck = 0, n = changeObjectsByRules(ctx, pages, {}, change, stuck);
    if (n < 0) ctx.scanIncomplete("the hidden layers");
    droppedMarks += std::max(0, n);
    droppedObjects += dropAnnots(ctx, pages, [&](Obj a) { return layerHides(a.getKey("/OC"), hidden); });
  }
  filterContent(ctx, pages, [](const std::string& tag, Obj) { return tag == "/OC"; }, {});
  dropKey(ctx, "/OC", [](Obj d) {
    Obj oc = d.getKey("/OC");
    return oc.isDictionary() && (nameIs(oc.getKey("/Type"), "/OCG") || nameIs(oc.getKey("/Type"), "/OCMD") || nameIs(d.getKey("/Type"), "/XObject") || nameIs(d.getKey("/Type"), "/Annot"));
  });
  if (pages.size() >= QPDFPageDocumentHelper(ctx.pdf).getAllPages().size()) root.removeKey("/OCProperties");
}

namespace {
bool fixDiscard(const FixupCtx& f) {
  Ctx& ctx = f.ctx;
  QPDF& pdf = ctx.pdf;
  Obj root = pdf.getRoot();
  auto annots = [&](const std::set<std::string>& kinds, bool except = false) {
    return dropAnnots(ctx, f.pages, [&](Obj a) { return (kinds.count(nameOf(a.getKey("/Subtype"))) > 0) != except; });
  };
  auto rootKey = [&](const char* k) {
    if (!root.hasKey(k)) return 0;
    root.removeKey(k);
    return 1;
  };
  auto pageKey = [&](const char* k) {
    int n = 0;
    for (auto& ph : f.pages) {
      if (!ph.getObjectHandle().hasKey(k)) continue;
      ph.getObjectHandle().removeKey(k);
      ++n;
    }
    return n;
  };
  auto actions = [&](const std::set<std::string>& kinds, bool except = false) {
    return dropActions(ctx, [&](const std::string& s, Obj) { return (kinds.count(s) > 0) != except; });
  };
  auto isImage = [](Obj d) { return nameIs(d.getKey("/Subtype"), "/Image"); };
  using Job = std::function<int()>;
  static const std::set<std::string> kArchiveSafe = {"GoTo", "GoToR", "GoToE", "URI", "Named", "Thread", "SubmitForm"};
  const std::map<std::string, std::pair<const char*, Job>> jobs = {
      {"javascript", {"JavaScript", [&] {
         int n = actions({"JavaScript"});
         dropName(pdf, "/JavaScript", n);
         return n + dropKey(ctx, "/JS", [](Obj d) { return nameIs(d.getKey("/S"), "/Rendition"); });
       }}},
      {"actions", {"actions", [&] {
         int n = actions({}, true);
         dropName(pdf, "/JavaScript", n);
         return n;
       }}},
      {"unsafe_actions", {"actions an archive may not hold", [&] {
         int n = actions(kArchiveSafe, true);
         dropName(pdf, "/JavaScript", n);
         return n;
       }}},
      {"form_actions", {"form actions", [&] { return actions({"SubmitForm", "ResetForm", "ImportData"}); }}},
      {"external_links", {"links to other files", [&] {
         int n = actions({"GoToR", "GoToE", "Launch"});
         if (n) dropAnnots(ctx, f.pages, [](Obj a) {
           return nameIs(a.getKey("/Subtype"), "/Link") && !a.hasKey("/A") && !a.hasKey("/Dest");
         });
         return n;
       }}},
      {"open_action", {"opening action", [&] { return rootKey("/OpenAction"); }}},
      {"embedded_files", {"embedded files", [&] {
         int n = annots({"/FileAttachment"}) + rootKey("/Collection") + dropKey(ctx, "/AF");
         dropName(pdf, "/EmbeddedFiles", n);
         return n + dropKey(ctx, "/EF");
       }}},
      {"thumbnails", {"page thumbnails", [&] { return pageKey("/Thumb"); }}},
      {"private_data", {"private data of other apps", [&] { return dropKey(ctx, "/PieceInfo"); }}},
      {"web_capture", {"web capture data", [&] {
         int n = rootKey("/SpiderInfo");
         dropName(pdf, "/IDS", n);
         dropName(pdf, "/URLS", n);
         return n;
       }}},
      {"alternate_images", {"alternate images", [&] { return dropKey(ctx, "/Alternates", isImage); }}},
      {"alternates_not_for_print", {"alternate images not meant for print", [&] {
         int n = 0;
         eachDictIn(ctx, [&](Obj d) {
           Obj alts = d.getKey("/Alternates");
           for (int i = alts.isArray() ? alts.getArrayNItems() - 1 : -1; i >= 0; --i) {
             Obj a = alts.getArrayItem(i);
             Obj p = a.isDictionary() ? a.getKey("/DefaultForPrinting") : Obj::newNull();
             if (p.isBool() && p.getBoolValue()) continue;
             alts.eraseItem(i);
             ++n;
           }
           if (alts.isArray() && alts.getArrayNItems() == 0) d.removeKey("/Alternates");
         });
         return n;
       }}},
      {"postscript", {"embedded PostScript", [&] {
         int n = 0;
         for (Obj o : pdf.getAllObjects()) {
           if (!o.isStream()) continue;
           Obj d = o.getDict();
           if (nameIs(d.getKey("/Subtype"), "/PS")) {
             o.replaceStreamData("", Obj::newNull(), Obj::newNull());
             d.replaceKey("/Subtype", Obj::newName("/Form"));
             d.replaceKey("/BBox", Obj::parse("[0 0 0 0]"));
             d.removeKey("/Level1");
             ++n;
           } else if (d.hasKey("/PS") || nameIs(d.getKey("/Subtype2"), "/PS")) {
             d.removeKey("/PS");
             d.removeKey("/Subtype2");
             ++n;
           }
         }
         return n;
       }}},
      {"opi", {"image replacement (OPI) data", [&] {
         return dropKey(ctx, "/OPI", [](Obj d) { return nameIs(d.getKey("/Subtype"), "/Image") || nameIs(d.getKey("/Subtype"), "/Form"); });
       }}},
      {"xfa", {"XFA form data", [&] {
         int n = rootKey("/NeedsRendering");
         Obj acro = root.getKey("/AcroForm");
         if (!acro.isDictionary() || !acro.hasKey("/XFA")) return n;
         acro.removeKey("/XFA");
         return n + 1;
       }}},
      {"form_fields", {"form fields", [&] { return annots({"/Widget"}) + rootKey("/AcroForm"); }}},
      {"signatures", {"signatures", [&] {
         size_t before = ctx.res.issues.size();
         stripSignatures(ctx, root);
         return ctx.res.issues.size() > before ? 1 : 0;
       }}},
      {"comments", {"comments", [&] {
         return annots({"/Link", "/Widget", "/PrinterMark", "/TrapNet", "/Screen", "/3D", "/RichMedia", "/Watermark"}, true);
       }}},
      {"annotations_except_links", {"annotations", [&] { return annots({"/Link"}, true) + rootKey("/AcroForm"); }}},
      {"multimedia", {"multimedia", [&] { return annots({"/Screen", "/Movie", "/Sound", "/RichMedia", "/3D"}); }}},
      {"printer_marks", {"printer's mark annotations", [&] { return annots({"/PrinterMark"}); }}},
      {"trap_networks", {"trap networks", [&] { return annots({"/TrapNet"}); }}},
      {"metadata", {"document metadata", [&] { return rootKey("/Metadata"); }}},
      {"object_metadata", {"metadata of single objects", [&] {
         return dropKey(ctx, "/Metadata", [&](Obj d) { return d.getObjGen() != root.getObjGen(); });
       }}},
      {"metadata_history", {"file lists in the metadata", [&] {
         int n = 0;
         for (Obj o : pdf.getAllObjects()) {
           if (!o.isStream() || !nameIs(o.getDict().getKey("/Subtype"), "/XML")) continue;
           XmpPacket x(o);
           if (x.remove("http://ns.adobe.com/xap/1.0/mm/", "Manifest")) {
             x.store();
             ++n;
           }
         }
         return n;
       }}},
      {"structure", {"tags", [&] { return dropStructure(ctx, f.pages); }}},
      {"standard_role_entries", {"role map entries for standard types", [&] {
         Obj tree = root.getKey("/StructTreeRoot");
         Obj rm = tree.isDictionary() ? tree.getKey("/RoleMap") : Obj::newNull();
         int n = 0;
         for (const std::string& k : rm.isDictionary() ? rm.getKeys() : std::set<std::string>()) {
           if (!standardType(k)) continue;
           rm.removeKey(k);
           ++n;
         }
         return n;
       }}},
      {"bookmarks", {"bookmarks", [&] {
         if (nameIs(root.getKey("/PageMode"), "/UseOutlines")) root.removeKey("/PageMode");
         return rootKey("/Outlines");
       }}},
      {"dead_bookmarks", {"bookmarks that lead nowhere", [&] { return dropDeadBookmarks(pdf); }}},
      {"dead_links", {"links that lead nowhere", [&] { return dropDeadLinks(ctx); }}},
      {"unused_destinations", {"unused destinations", [&] { return dropUnusedTargets(pdf); }}},
      {"output_intents", {"output intents", [&] { return rootKey("/OutputIntents") + pageKey("/OutputIntents"); }}},
      {"page_labels", {"page labels", [&] { return rootKey("/PageLabels"); }}},
      {"page_transitions", {"page transitions", [&] { return pageKey("/Trans") + pageKey("/Dur") + pageKey("/PresSteps"); }}},
      {"articles", {"article threads", [&] { return rootKey("/Threads") + pageKey("/B"); }}},
      {"viewports", {"measuring areas", [&] { return pageKey("/VP"); }}},
      {"job_tickets", {"job tickets", [&] {
         int n = rootKey("/JT");
         Obj pi = root.getKey("/PieceInfo");
         for (const std::string& k : pi.isDictionary() ? pi.getKeys() : std::set<std::string>()) {
           std::string l = lowerAscii(k);
           if (l.find("jobticket") == std::string::npos && l.find("jdf") == std::string::npos) continue;
           pi.removeKey(k);
           ++n;
         }
         return n;
       }}},
      {"halftones", {"halftones", [&] { return dropKey(ctx, "/HT") + dropKey(ctx, "/HTP"); }}},
      {"halftones_not_for_print_exchange", {"halftones of other types than 1 and 5", [&] {
         return dropKey(ctx, "/HT", [](Obj d) {
           Obj ht = d.getKey("/HT");
           if (ht.isStream()) ht = ht.getDict();
           double t = ht.isDictionary() ? numOf(ht.getKey("/HalftoneType"), 0) : 1;
           return t != 1 && t != 5;
         });
       }}},
      {"compatibility_sections", {"compatibility sections", [&] { return filterContent(ctx, f.pages, nullptr, {"BX", "EX"}); }}},
      {"char_sets", {"glyph lists of Type 1 fonts", [&] { return dropKey(ctx, "/CharSet"); }}},
      {"cid_sets", {"glyph lists of CID fonts", [&] { return dropKey(ctx, "/CIDSet"); }}},
      {"cxf", {"spot color measurements", [&] { return dropKey(ctx, "/SpectralData"); }}},
      {"document_parts", {"document parts", [&] { return rootKey("/DPartRoot") + pageKey("/DPart"); }}},
  };
  std::vector<std::string> what = fixParamList(f.fix, "what");
  int total = 0;
  for (const std::string& w : what) {
    auto it = jobs.find(w);
    if (it == jobs.end()) continue;
    int n = it->second.second();
    if (n) f.note("removed " + std::string(it->second.first));
    total += n;
  }
  if (!total) f.fail("nothing to remove");
  return true;
}

bool fixObjects(const FixupCtx& f) {
  static const std::map<std::string, std::pair<ObjectChange::What, const char*>> kinds = {
      {"objects.remove", {ObjectChange::kRemove, "removed"}},
      {"objects.set", {ObjectChange::kSet, "changed"}},
      {"content.bring_to_front", {ObjectChange::kFront, "brought to the front"}},
      {"content.send_to_back", {ObjectChange::kBack, "sent to the back"}}};
  auto kind = kinds.at(f.fix.id);
  ObjectChange change;
  change.what = kind.first;
  if (change.what == ObjectChange::kSet) {
    Obj gs = Obj::newDictionary();
    auto number = [&](const char* p, const char* k) {
      if (f.has(p)) gs.replaceKey(k, Obj::newReal(f.num(p), 4, true));
    };
    auto choice = [&](const char* p, const char* k, const std::vector<std::string>& names) {
      auto it = std::find(names.begin(), names.end(), f.str(p));
      if (it != names.end()) gs.replaceKey(k, Obj::newInteger(it - names.begin()));
    };
    if (f.has("overprint")) {
      gs.replaceKey("/OP", Obj::newBool(f.flag("overprint")));
      gs.replaceKey("/op", Obj::newBool(f.flag("overprint")));
    }
    if (f.has("overprint_mode")) gs.replaceKey("/OPM", Obj::newInteger(f.str("overprint_mode") == "1" ? 1 : 0));
    number("fill_alpha", "/ca");
    number("stroke_alpha", "/CA");
    if (f.has("blend_mode")) gs.replaceKey("/BM", Obj::newName("/" + f.str("blend_mode")));
    number("line_width", "/LW");
    choice("line_cap", "/LC", {"butt", "round", "square"});
    choice("line_join", "/LJ", {"miter", "round", "bevel"});
    if (f.has("rendering_intent")) gs.replaceKey("/RI", Obj::newName("/" + f.str("rendering_intent")));
    number("smoothness", "/SM");
    number("flatness", "/FL");
    change.state = gs;
    if (f.has("render_mode")) {
      const std::string& m = f.str("render_mode");
      change.render = m == "fill" ? 0 : m == "stroke" ? 1 : m == "fill_and_stroke" ? 2 : 3;
    }
    if (f.has("color") || f.has("spot")) {
      ColorValue look;
      if (!parseColorText(f.has("color") ? f.str("color") : "cmyk 0 0 0 100", look)) {
        f.fail("colour \"" + f.str("color") + "\" not understood");
        return true;
      }
      if (f.has("spot")) {
        change.color = separationSpace(f.ctx, f.str("spot"), look);
        change.tints = "1";
      } else {
        change.color = familySpace(look);
        if (!change.color.isName()) change.color = f.ctx.pdf.makeIndirectObject(change.color);
        for (double v : look.values) change.tints += (change.tints.empty() ? "" : " ") + fmtFixed(v, 4);
      }
    }
  }
  std::vector<std::string> rules;
  if (f.has("objects")) {
    rules = ruleIdsFor(f.ctx, f.str("objects"));
    if (rules.empty()) {
      f.fail("the check \"" + f.str("objects") + "\" is not in this profile");
      return true;
    }
  } else {
    change.all = true;
  }
  int stuck = 0;
  int n = changeObjectsByRules(f.ctx, f.pages, rules, change, stuck);
  if (n < 0) f.fail("the check \"" + f.str("objects") + "\" cannot select objects");
  else if (n == 0) f.fail("no object matched");
  else f.note(countOf(n, "object ", "objects ") + kind.second);
  if (stuck) f.ctx.issue("FIX_INCOMPLETE", f.fix.id + ": " + countOf(stuck, "object", "objects") + " could not be changed on its own", false);
  return true;
}

bool fixPageInsert(const FixupCtx& f) {
  QPDFPageDocumentHelper dh(f.ctx.pdf);
  bool before = f.str("where") == "before", copy = f.flag("duplicate");
  int count = std::clamp(static_cast<int>(std::lround(f.num("count"))), 1, 100);
  std::vector<QPDFPageObjectHelper> chosen;
  for (size_t i = 0; i < f.pages.size(); ++i) {
    if (pageWanted(f.str("pages"), f.indexOf(i) + 1, f.pageCount)) chosen.push_back(f.pages[i]);
  }
  for (QPDFPageObjectHelper ph : chosen) {
    for (int k = 0; k < count; ++k) {
      Obj page = Obj::newDictionary();
      if (copy) {
        page = ph.shallowCopyPage().getObjectHandle();
        page.removeKey("/StructParents");
        page.removeKey("/B");
        if (!f.flag("annotations")) page.removeKey("/Annots");
        Obj annots = page.getKey("/Annots"), own = Obj::newArray();
        for (int i = 0; annots.isArray() && i < annots.getArrayNItems(); ++i) {
          Obj a = annots.getArrayItem(i);
          if (!a.isDictionary() || nameIs(a.getKey("/Subtype"), "/Widget") || nameIs(a.getKey("/Subtype"), "/Popup")) continue;
          a = a.shallowCopy();
          for (const char* key : {"/StructParent", "/P", "/Popup", "/IRT"}) a.removeKey(key);
          own.appendItem(f.ctx.pdf.makeIndirectObject(a));
        }
        if (own.getArrayNItems()) page.replaceKey("/Annots", own);
        else page.removeKey("/Annots");
      } else {
        page.replaceKey("/Type", Obj::newName("/Page"));
        page.replaceKey("/Resources", Obj::newDictionary());
        for (const char* b : {"/MediaBox", "/CropBox", "/BleedBox", "/TrimBox", "/ArtBox", "/Rotate", "/UserUnit"}) {
          Obj v = ph.getAttribute(b, false);
          if (!v.isNull()) page.replaceKey(b, v.isArray() ? v.shallowCopy() : v);
        }
        page = f.ctx.pdf.makeIndirectObject(page);
      }
      dh.addPageAt(QPDFPageObjectHelper(page), before, ph);
    }
  }
  int n = static_cast<int>(chosen.size()) * count;
  if (n) f.note((copy ? "duplicated " : "inserted ") + countOf(n, copy ? "page" : "empty page", copy ? "pages" : "empty pages"));
  return true;
}

bool fixPageRemove(const FixupCtx& f) {
  std::set<int> gone;
  if (f.fix.id == "page.remove_empty") {
    Events ev;
    try {
      gatherDocumentFacts(f.ctx, ev);
      gatherPageFacts(f.ctx, ev);
    } catch (...) {
      f.fail("the pages could not be read");
      return true;
    }
    std::set<int> used;
    for (const PaintEvent& e : ev.paints) if (!e.noPaint) used.insert(e.page);
    for (const TextEvent& e : ev.texts) used.insert(e.page);
    for (const ImageEvent& e : ev.images) used.insert(e.page);
    for (size_t i = 0; i < f.pages.size(); ++i) {
      Obj annots = f.pages[i].getObjectHandle().getKey("/Annots");
      if (!used.count(f.indexOf(i) + 1) && (!annots.isArray() || annots.getArrayNItems() == 0)) gone.insert(static_cast<int>(i));
    }
  } else {
    for (size_t i = 0; i < f.pages.size(); ++i) {
      if (pageWanted(f.str("pages"), f.indexOf(i) + 1, f.pageCount)) gone.insert(static_cast<int>(i));
    }
  }
  if (gone.empty() || static_cast<int>(gone.size()) >= f.pageCount) {
    f.fail(gone.empty() ? "no page to remove" : "every page would go, so none was removed");
    return true;
  }
  QPDFPageDocumentHelper dh(f.ctx.pdf);
  std::vector<QPDFPageObjectHelper> dead;
  for (int i : gone) dead.push_back(f.pages[static_cast<size_t>(i)]);
  for (auto& ph : dead) dh.removePage(ph);
  dropDeadLinks(f.ctx);
  dropDeadBookmarks(f.ctx.pdf);
  f.note("removed " + countOf(static_cast<int>(gone.size()), "page", "pages"));
  return true;
}

bool fixPageOutline(const FixupCtx& f) {
  std::vector<std::string> boxes = fixParamList(f.fix, "boxes");
  double lw = f.num("line_width") > 0 ? f.num("line_width") : 0.25;
  ColorValue col;
  if (!parseColorText(f.str("color"), col)) {
    f.fail("colour \"" + f.str("color") + "\" not understood");
    return true;
  }
  int n = 0;
  for (const std::string& b : boxes) {
    std::string key = boxKey(b), space;
    Obj layer = f.has("layer") ? findOrAddLayer(f.ctx, f.str("layer") + (boxes.size() > 1 ? " " + key : ""), "") : Obj();
    Obj res = Obj::newDictionary();
    std::string ink = fillOp(col, true);
    if (f.has("spot")) {
      Obj cs = Obj::newDictionary();
      cs.replaceKey("/KuraC", separationSpace(f.ctx, f.str("spot"), col));
      res.replaceKey("/ColorSpace", cs);
      ink = "/KuraC CS 1 SCN";
    }
    for (auto& ph : f.pages) {
      double r[4];
      if (!readBox(ph.getObjectHandle().getKey("/" + key), r) && !(key == "MediaBox" || key == "CropBox")) continue;
      if (!readBox(boxOnPage(ph, key), r)) continue;
      double w = r[2] - r[0], h = r[3] - r[1];
      Obj form = formOf(f.ctx, "q " + ink + " " + fmtFixed(lw, 3) + " w " + fmtFixed(lw / 2, 3) + " " + fmtFixed(lw / 2, 3) + " " +
                                   fmtFixed(w - lw, 3) + " " + fmtFixed(h - lw, 3) + " re S Q", w, h, res);
      std::vector<QPDFPageObjectHelper> one{ph};
      n += placeFormOnPages(f.ctx, one, form, w, h, 0, 0, "lower_left", key, 1, 0, false, "/KuraBox" + key, layer);
    }
  }
  if (n) f.note("outlined " + countOf(n, "page box", "page boxes"));
  else f.fail("no page has the box");
  return true;
}

bool fixPageScaleContent(const FixupCtx& f) {
  double sc = f.num("percent") / 100;
  if (sc <= 0 || std::fabs(sc - 1) < 1e-6) return true;
  const std::string& anchor = f.str("anchor");
  for (auto& ph : f.pages) {
    double r[4];
    if (!readBox(boxOnPage(ph, "CropBox"), r)) continue;
    double x = anchor.find("left") != std::string::npos ? r[0] : anchor.find("right") != std::string::npos ? r[2] : (r[0] + r[2]) / 2;
    double y = anchor.find("lower") != std::string::npos ? r[1] : anchor.find("upper") != std::string::npos ? r[3] : (r[1] + r[3]) / 2;
    transformPageContent(f.ctx, ph, sc, sc, x - sc * x, y - sc * y);
    transformAnnots(ph.getObjectHandle(), sc, sc, x - sc * x, y - sc * y);
  }
  f.note("scaled the content of " + countOf(static_cast<int>(f.pages.size()), "page", "pages"));
  return true;
}

bool fixPageNestBoxes(const FixupCtx& f) {
  int n = 0;
  for (auto& ph : f.pages) {
    Obj page = ph.getObjectHandle();
    double outer[4];
    if (!readBox(ph.getAttribute("/MediaBox", true), outer)) continue;
    bool changed = false;
    auto fit = [&](const char* key) {
      double r[4];
      if (!page.hasKey(key)) return;
      if (!readBox(page.getKey(key), r)) {
        page.removeKey(key);
        changed = true;
        return;
      }
      double in[4] = {std::max(r[0], outer[0]), std::max(r[1], outer[1]), std::min(r[2], outer[2]), std::min(r[3], outer[3])};
      if (in[2] <= in[0] || in[3] <= in[1]) {
        page.removeKey(key);
        changed = true;
        return;
      }
      bool same = true;
      for (int i = 0; i < 4; ++i) same = same && std::fabs(in[i] - r[i]) < 1e-3;
      if (!same) {
        page.replaceKey(key, newBox(in[0], in[1], in[2], in[3]));
        changed = true;
      }
      std::copy(in, in + 4, outer);
    };
    if (page.hasKey("/TrimBox") && page.hasKey("/ArtBox")) {
      page.removeKey("/ArtBox");
      changed = true;
    }
    fit("/CropBox");
    fit("/BleedBox");
    fit(page.hasKey("/TrimBox") ? "/TrimBox" : "/ArtBox");
    if (changed) ++n;
  }
  if (n) f.note("put the page boxes of " + countOf(n, "page", "pages") + " inside each other");
  else f.fail("the page boxes are nested already");
  return true;
}

bool fixPageUserUnit(const FixupCtx& f) {
  double u = f.num("factor");
  if (u <= 0) return true;
  for (auto& ph : f.pages) {
    Obj page = ph.getObjectHandle();
    double now = page.getKey("/UserUnit").isNumber() ? page.getKey("/UserUnit").getNumericValue() : 1;
    double want = f.flag("keep_size") ? u : now * u;
    if (f.flag("keep_size")) {
      double sc = now / u;
      transformPageContent(f.ctx, ph, sc, sc, 0, 0);
      transformAnnots(page, sc, sc, 0, 0);
      for (const char* b : {"/MediaBox", "/CropBox", "/BleedBox", "/TrimBox", "/ArtBox"}) {
        double r[4];
        if (readBox(b == std::string("/MediaBox") ? ph.getAttribute(b, true) : page.getKey(b), r))
          page.replaceKey(b, newBox(r[0] * sc, r[1] * sc, r[2] * sc, r[3] * sc));
      }
    }
    if (std::fabs(want - 1) < 1e-9) page.removeKey("/UserUnit");
    else page.replaceKey("/UserUnit", Obj::newReal(want, 4, true));
  }
  f.note("set the page scaling of " + countOf(static_cast<int>(f.pages.size()), "page", "pages"));
  return true;
}

bool fixPageSizeBox(const FixupCtx& f) {
  std::string target = boxKey(f.str("box")), from = boxKey(f.str("from"));
  const std::string& anchor = f.str("anchor");
  int n = 0;
  for (auto& ph : f.pages) {
    Obj page = ph.getObjectHandle();
    if (f.str("when") == "missing" && page.hasKey("/" + target)) continue;
    double r[4];
    if (!readBox(boxOnPage(ph, from), r)) continue;
    double w = f.num("width") > 0 ? f.num("width") : r[2] - r[0], h = f.num("height") > 0 ? f.num("height") : r[3] - r[1];
    w += f.num("add_width");
    h += f.num("add_height");
    if (w <= 0 || h <= 0) continue;
    double x = anchor.find("left") != std::string::npos ? r[0] : anchor.find("right") != std::string::npos ? r[2] - w : (r[0] + r[2] - w) / 2;
    double y = anchor.find("lower") != std::string::npos || anchor == "bottom" ? r[1]
               : anchor.find("upper") != std::string::npos || anchor == "top" ? r[3] - h : (r[1] + r[3] - h) / 2;
    x += f.num("x");
    y += f.num("y");
    double m[4], to[4] = {x, y, x + w, y + h};
    keepTrim(ph, target, to);
    if (target != "MediaBox" && readBox(ph.getAttribute("/MediaBox", true), m) &&
        (x < m[0] - 1e-3 || y < m[1] - 1e-3 || x + w > m[2] + 1e-3 || y + h > m[3] + 1e-3)) {
      double all[4] = {std::min(m[0], x), std::min(m[1], y), std::max(m[2], x + w), std::max(m[3], y + h)};
      if (!page.hasKey("/CropBox")) keepTrim(ph, "MediaBox", all);
      page.replaceKey("/MediaBox", newBox(all[0], all[1], all[2], all[3]));
    }
    page.replaceKey("/" + target, newBox(x, y, x + w, y + h));
    ++n;
  }
  if (n) f.note("set the " + target + " on " + countOf(n, "page", "pages"));
  else f.fail("no page needed it");
  return true;
}

bool fixPageScaleToBleed(const FixupCtx& f) {
  double a = f.num("amount"), most = f.num("max_distortion") / 100;
  int n = 0, left = 0;
  for (auto& ph : f.pages) {
    double t[4], m[4];
    Obj page = ph.getObjectHandle();
    if (a <= 0 || !readBox(boxOnPage(ph, "TrimBox"), t) || !readBox(ph.getAttribute("/MediaBox", true), m)) continue;
    double w = t[2] - t[0], h = t[3] - t[1], sx = (w + 2 * a) / w, sy = (h + 2 * a) / h;
    if (most <= 0) {
      sx = sy = std::max(sx, sy);
    } else if (std::fabs(sx / sy - 1) > most && std::fabs(sy / sx - 1) > most) {
      ++left;
      continue;
    }
    double cx = (t[0] + t[2]) / 2, cy = (t[1] + t[3]) / 2;
    transformPageContent(f.ctx, ph, sx, sy, cx - sx * cx, cy - sy * cy);
    transformAnnots(page, sx, sy, cx - sx * cx, cy - sy * cy);
    double b[4] = {t[0] - a, t[1] - a, t[2] + a, t[3] + a};
    if (b[0] < m[0] || b[1] < m[1] || b[2] > m[2] || b[3] > m[3]) {
      page.replaceKey("/MediaBox", newBox(std::min(m[0], b[0]), std::min(m[1], b[1]), std::max(m[2], b[2]), std::max(m[3], b[3])));
      page.removeKey("/CropBox");
    }
    page.replaceKey("/TrimBox", newBox(t[0], t[1], t[2], t[3]));
    page.replaceKey("/BleedBox", newBox(b[0], b[1], b[2], b[3]));
    ++n;
  }
  if (n) f.note("scaled " + countOf(n, "page", "pages") + " up to fill the bleed");
  if (left) f.fail(countOf(left, "page", "pages") + " would be distorted too much");
  return true;
}

bool fixVersion(const FixupCtx& f) {
  std::string want = f.str("version"), now = f.ctx.pdf.getPDFVersion();
  Obj own = f.ctx.pdf.getRoot().getKey("/Version");
  if (own.isName() && std::atof(own.getName().substr(1).c_str()) > std::atof(now.c_str())) now = own.getName().substr(1);
  if (f.flag("minimum") && std::atof(now.c_str()) >= std::atof(want.c_str())) {
    f.fail("the file is PDF " + now + " already");
    return true;
  }
  f.ctx.pdf.getRoot().removeKey("/Version");
  f.ctx.outVersion = want;
  f.note("the file is written as PDF " + want);
  return true;
}

bool fixCompressObjects(const FixupCtx& f) {
  const std::string& m = f.str("mode");
  f.ctx.objectStreams = m == "none" ? 0 : 2;
  f.note(m == "none" ? "objects are written one by one" : "small objects are packed together");
  return true;
}

std::string toUtf8(const std::string& s) {
  std::string o;
  for (unsigned char c : s) {
    if (c < 0x80) {
      o += static_cast<char>(c);
    } else {
      o += static_cast<char>(0xC0 | (c >> 6));
      o += static_cast<char>(0x80 | (c & 0x3F));
    }
  }
  return o;
}

bool programAtHand(Obj o) {
  if (nameIs(o.getKey("/Subtype"), "/Type3")) return true;
  Obj below = o.getKey("/DescendantFonts");
  if (below.isArray() && below.getArrayNItems() == 1 && below.getArrayItem(0).isDictionary()) o = below.getArrayItem(0);
  if (o.getKey("/FontDescriptor").isDictionary()) o = o.getKey("/FontDescriptor");
  return o.hasKey("/FontFile") || o.hasKey("/FontFile2") || o.hasKey("/FontFile3");
}
bool fixNamesUtf8(const FixupCtx& f) {
  int n = 0;
  auto fix = [&](Obj v) {
    if (!v.isName() || validUtf8(v.getName())) return Obj::newNull();
    ++n;
    return Obj::newName(toUtf8(v.getName()));
  };
  auto list = [&](Obj arr) {
    for (int i = 0; arr.isArray() && i < arr.getArrayNItems(); ++i) {
      Obj v = fix(arr.getArrayItem(i));
      if (!v.isNull()) arr.setArrayItem(i, v);
    }
  };
  std::function<void(Obj, int)> walk = [&](Obj o, int depth) {
    if (depth > 64) return;
    if (o.isStream()) o = o.getDict();
    if (o.isArray()) {
      if (o.getArrayNItems() > 1 && nameIs(o.getArrayItem(0), "/Separation")) {
        Obj v = fix(o.getArrayItem(1));
        if (!v.isNull()) o.setArrayItem(1, v);
      } else if (o.getArrayNItems() > 1 && nameIs(o.getArrayItem(0), "/DeviceN")) {
        list(o.getArrayItem(1));
      }
      for (int i = 0; i < o.getArrayNItems(); ++i) {
        if (!o.getArrayItem(i).isIndirect()) walk(o.getArrayItem(i), depth + 1);
      }
      return;
    }
    if (!o.isDictionary()) return;
    for (const char* k : {"/BaseFont", "/FontName", "/CMapName", "/S", "/SeparationColorNames"}) {
      if (nameIs(o.getKey("/Type"), "/Font") && !programAtHand(o)) continue;
      if (nameIs(o.getKey("/Type"), "/FontDescriptor") && !programAtHand(o)) continue;
      if (k == std::string("/S") && !o.hasKey("/P") && !nameIs(o.getKey("/Type"), "/StructElem")) continue;
      Obj v = fix(o.getKey(k));
      if (!v.isNull()) o.replaceKey(k, v);
    }
    for (const char* k : {"/Colorants", "/RoleMap", "/ClassMap"}) {
      Obj d = o.getKey(k);
      if (!d.isDictionary()) continue;
      for (const std::string& key : d.getKeys()) {
        Obj v = fix(d.getKey(key));
        if (!v.isNull()) d.replaceKey(key, v);
        if (validUtf8(key)) continue;
        d.replaceKey(toUtf8(key), d.getKey(key));
        d.removeKey(key);
        ++n;
      }
    }
    for (const std::string& k : o.getKeys()) {
      Obj v = o.getKey(k);
      if (!v.isIndirect() && (v.isDictionary() || v.isArray())) walk(v, depth + 1);
    }
  };
  for (Obj o : f.ctx.pdf.getAllObjects()) walk(o, 0);
  if (n) f.note("wrote " + countOf(n, "name", "names") + " as UTF-8");
  else f.fail("every name is UTF-8 already");
  return true;
}

bool fixMetadataSet(const FixupCtx& f) {
  if (!f.has("namespace") || !f.has("name")) return true;
  setXmpProperty(f.ctx.pdf, f.str("namespace"), f.has("prefix") ? f.str("prefix") : "ns1", f.str("name"), f.str("value"));
  f.note("set " + f.str("name") + " in the metadata");
  return true;
}

bool fixMetadataRebuild(const FixupCtx& f) {
  std::string why;
  int n = rebuildMetadata(f.ctx, f.str("rules"), f.flag("only_if_invalid"), why);
  if (n) f.note("wrote the metadata anew" + (why.empty() ? "" : " (" + why + ")"));
  else f.fail("the metadata follows the rules already");
  return true;
}

bool fixSpotToProcess(const FixupCtx& f) {
  InkRule rule;
  rule.match = f.str("match");
  if (f.has("color") && !parseColorText(f.str("color"), rule.look)) {
    f.fail("colour \"" + f.str("color") + "\" not understood");
    return true;
  }
  std::set<std::string> used, failures;
  int n = mapInks(f.ctx, {rule}, used, failures);
  if (n) f.note("turned " + countOf(static_cast<int>(used.size()), "spot colour", "spot colours") + " into process colour");
  else f.fail("no spot colour matched");
  for (const std::string& why : failures) f.ctx.issue("FIX_INCOMPLETE", f.fix.id + ": " + why, false);
  return true;
}

bool fixSpotLook(const FixupCtx& f) {
  ColorValue look;
  std::map<std::string, ColorValue> library;
  if (f.has("library")) {
    for (const LibColor& c : loadColorLibrary(resolvePath(f, f.str("library")))) library.emplace(plainSpotName(c.name), c.look);
    if (library.empty()) {
      f.fail("no spot colour library could be read from \"" + f.str("library") + "\"");
      return true;
    }
  } else if (!parseColorText(f.str("look"), look)) {
    f.fail("colour \"" + f.str("look") + "\" not understood");
    return true;
  }
  const std::string match = f.has("match") ? f.str("match") : ".*";
  int n = 0;
  std::map<std::string, Obj> made;
  std::function<void(Obj, int)> walk = [&](Obj o, int depth) {
    if (depth > 64) return;
    if (o.isStream()) o = o.getDict();
    if (o.isArray() && o.getArrayNItems() == 4 && nameIs(o.getArrayItem(0), "/Separation") && o.getArrayItem(1).isName()) {
      std::string name = o.getArrayItem(1).getName().substr(1);
      if (name == "All" || name == "None" || !regexLikeMatch(match, name)) return;
      if (!library.empty()) {
        auto known = library.find(plainSpotName(name));
        if (known == library.end()) return;
        look = known->second;
      }
      Obj& cs = made[name];
      if (!cs.isInitialized()) cs = separationSpace(f.ctx, name, look);
      o.setArrayItem(2, cs.getArrayItem(2));
      o.setArrayItem(3, cs.getArrayItem(3));
      ++n;
      return;
    }
    if (o.isArray()) {
      for (int i = 0; i < o.getArrayNItems(); ++i) {
        if (!o.getArrayItem(i).isIndirect()) walk(o.getArrayItem(i), depth + 1);
      }
    } else if (o.isDictionary()) {
      for (const std::string& k : o.getKeys()) {
        Obj v = o.getKey(k);
        if (!v.isIndirect() && (v.isDictionary() || v.isArray())) walk(v, depth + 1);
      }
    }
  };
  for (Obj o : f.ctx.pdf.getAllObjects()) walk(o, 0);
  if (n) f.note("set how " + countOf(n, "spot colour definition looks", "spot colour definitions look"));
  else f.fail("no spot colour matched");
  return true;
}

bool fixHalftone(const FixupCtx& f) {
  static const std::map<std::string, std::string> shapes = {
      {"round", "Round"}, {"ellipse", "Ellipse"}, {"line", "Line"}, {"square", "Square"}, {"cross", "Cross"},
      {"diamond", "Diamond"}, {"cosine", "CosineDot"}, {"double", "Double"}, {"simple", "SimpleDot"}, {"rhomboid", "Rhomboid"}};
  Obj ht = Obj::newDictionary();
  ht.replaceKey("/Type", Obj::newName("/Halftone"));
  ht.replaceKey("/HalftoneType", Obj::newInteger(5));
  std::istringstream all(f.str("screens"));
  std::string part;
  int n = 0;
  while (std::getline(all, part, ';')) {
    std::vector<std::string> w;
    std::istringstream in(part);
    for (std::string s; in >> s;) w.push_back(s);
    if (w.size() < 4) continue;
    auto shape = shapes.find(lowerAscii(w.back()));
    double angle = std::atof(w[w.size() - 2].c_str()), lpi = std::atof(w[w.size() - 3].c_str());
    std::string name = w[0];
    for (size_t i = 1; i + 3 < w.size(); ++i) name += " " + w[i];
    if (shape == shapes.end() || lpi <= 0) {
      f.fail("the screen \"" + part + "\" was not understood");
      return true;
    }
    Obj one = Obj::newDictionary();
    one.replaceKey("/Type", Obj::newName("/Halftone"));
    one.replaceKey("/HalftoneType", Obj::newInteger(1));
    one.replaceKey("/Frequency", Obj::newReal(lpi, 3, true));
    one.replaceKey("/Angle", Obj::newReal(angle, 3, true));
    one.replaceKey("/SpotFunction", Obj::newName("/" + shape->second));
    ht.replaceKey("/" + name, one);
    ++n;
  }
  if (!n) return true;
  if (!ht.hasKey("/Default")) {
    Obj one = Obj::parse("<< /Type /Halftone /HalftoneType 1 /Frequency 60 /Angle 45 /SpotFunction /Round >>");
    ht.replaceKey("/Default", one);
  }
  scrubExtGStates(f.ctx, {"/HT"});
  Obj gs = Obj::newDictionary();
  gs.replaceKey("/Type", Obj::newName("/ExtGState"));
  gs.replaceKey("/HT", f.ctx.pdf.makeIndirectObject(ht));
  if (f.has("origin_x") || f.has("origin_y")) {
    Obj at = Obj::newArray();
    at.appendItem(Obj::newReal(f.num("origin_x"), 3, true));
    at.appendItem(Obj::newReal(f.num("origin_y"), 3, true));
    gs.replaceKey("/HTO", at);
  }
  gs = f.ctx.pdf.makeIndirectObject(gs);
  for (auto& ph : f.pages) {
    Obj res = ph.getAttribute("/Resources", true);
    if (!res.isDictionary()) continue;
    Obj egs = res.getKey("/ExtGState");
    if (!egs.isDictionary()) {
      egs = Obj::newDictionary();
      res.replaceKey("/ExtGState", egs);
    }
    egs.replaceKey("/KuraHT", gs);
    ph.addPageContents(Obj::newStream(&f.ctx.pdf, std::string("/KuraHT gs\n")), true);
  }
  f.note("set screens for " + countOf(n, "ink", "inks"));
  return true;
}

bool fixLayerRemove(const FixupCtx& f) {
  std::vector<Obj> groups = matchingLayers(f.ctx, f.str("match"));
  if (groups.empty()) {
    f.fail("no layer matched");
    return true;
  }
  if (f.str("content") == "as_shown") {
    std::set<QPDFObjGen> hidden = hiddenLayers(f.ctx);
    auto cut = std::stable_partition(groups.begin(), groups.end(), [&](Obj g) { return g.isIndirect() && hidden.count(g.getObjGen()); });
    std::vector<Obj> off(groups.begin(), cut), on(cut, groups.end());
    if (!off.empty()) removeLayers(f.ctx, f.pages, off, true);
    if (!on.empty()) removeLayers(f.ctx, f.pages, on, false);
  } else {
    removeLayers(f.ctx, f.pages, groups, f.str("content") != "keep");
  }
  f.note("removed " + countOf(static_cast<int>(groups.size()), "layer", "layers"));
  return true;
}

bool fixLayerRepair(const FixupCtx& f) {
  if (!f.ctx.pdf.getRoot().getKey("/OCProperties").isDictionary()) {
    f.fail("the document has no layers");
    return true;
  }
  size_t before = f.ctx.res.issues.size();
  handleOptionalContent(f.ctx, f.ctx.pdf.getRoot());
  if (f.ctx.res.issues.size() > before) f.note("made the layer settings unambiguous");
  else f.fail("the layer settings are fine already");
  return true;
}

bool fixLaunchToLink(const FixupCtx& f) {
  int n = 0;
  eachDictIn(f.ctx, [&](Obj d) {
    if (!nameIs(d.getKey("/S"), "/Launch")) return;
    Obj file = d.getKey("/F");
    if (file.isNull() && d.getKey("/Win").isDictionary()) file = d.getKey("/Win").getKey("/F");
    Obj named = file.isDictionary() ? (file.getKey("/UF").isString() ? file.getKey("/UF") : file.getKey("/F")) : file;
    std::string name = named.isString() ? lowerAscii(named.getUTF8Value()) : std::string();
    if (name.size() < 4 || name.compare(name.size() - 4, 4, ".pdf") != 0) return;
    d.replaceKey("/S", Obj::newName("/GoToR"));
    d.replaceKey("/F", file);
    d.replaceKey("/D", Obj::parse("[0 /Fit]"));
    for (const char* k : {"/Win", "/Mac", "/Unix"}) d.removeKey(k);
    ++n;
  });
  if (n) f.note("turned " + countOf(n, "action", "actions") + " that open a PDF into links");
  else f.fail("no action opens a PDF");
  return true;
}

bool fixLinkDescribe(const FixupCtx& f) {
  Targets to(f.ctx.pdf);
  std::map<QPDFObjGen, int> no;
  int i = 0, n = 0;
  for (auto& ph : QPDFPageDocumentHelper(f.ctx.pdf).getAllPages()) no[ph.getObjectHandle().getObjGen()] = ++i;
  for (auto& ph : f.pages) {
    Obj annots = ph.getObjectHandle().getKey("/Annots");
    for (int k = 0; annots.isArray() && k < annots.getArrayNItems(); ++k) {
      Obj a = annots.getArrayItem(k);
      if (!a.isDictionary() || !nameIs(a.getKey("/Subtype"), "/Link")) continue;
      if (a.getKey("/Contents").isString() && !a.getKey("/Contents").getUTF8Value().empty()) continue;
      Obj act = a.getKey("/A"), dest = a.getKey("/Dest");
      std::string text;
      if (act.isDictionary() && act.getKey("/URI").isString()) text = act.getKey("/URI").getUTF8Value();
      if (act.isDictionary() && nameIs(act.getKey("/S"), "/GoTo")) dest = act.getKey("/D");
      if (dest.isName() || dest.isString()) {
        auto it = to.names.find(dest.isName() ? dest.getName() : dest.getStringValue());
        dest = it == to.names.end() ? Obj::newNull() : it->second.isDictionary() ? it->second.getKey("/D") : it->second;
      }
      if (text.empty() && dest.isArray() && dest.getArrayNItems()) {
        auto it = dest.getArrayItem(0).isIndirect() ? no.find(dest.getArrayItem(0).getObjGen()) : no.end();
        if (it != no.end()) text = "Page " + std::to_string(it->second);
      }
      if (text.empty() && act.isDictionary()) {
        Obj file = act.getKey("/F");
        if (file.isDictionary()) file = file.getKey("/UF").isString() ? file.getKey("/UF") : file.getKey("/F");
        if (file.isString()) text = file.getUTF8Value();
      }
      if (text.empty()) continue;
      a.replaceKey("/Contents", Obj::newUnicodeString(text));
      ++n;
    }
  }
  if (n) f.note("described " + countOf(n, "link", "links"));
  else f.fail("every link is described already");
  return true;
}

bool fixAttachmentRepair(const FixupCtx& f) {
  QPDF& pdf = f.ctx.pdf;
  Obj names = pdf.getRoot().getKey("/Names");
  static const std::map<std::string, std::string> types = {
      {"pdf", "application/pdf"}, {"htm", "text/html"}, {"html", "text/html"}, {"xml", "text/xml"}, {"txt", "text/plain"},
      {"csv", "text/csv"}, {"json", "application/json"}, {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"}, {"png", "image/png"},
      {"tif", "image/tiff"}, {"tiff", "image/tiff"}, {"gif", "image/gif"}, {"zip", "application/zip"}, {"rtf", "application/rtf"},
      {"xls", "application/vnd.ms-excel"}, {"doc", "application/msword"}, {"ppt", "application/vnd.ms-powerpoint"},
      {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
      {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
      {"pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
      {"odt", "application/vnd.oasis.opendocument.text"}, {"ods", "application/vnd.oasis.opendocument.spreadsheet"},
      {"odp", "application/vnd.oasis.opendocument.presentation"}};
  std::vector<std::string> what = fixParamList(f.fix, "what");
  auto on = [&](const char* w) { return what.empty() || std::find(what.begin(), what.end(), w) != what.end(); };
  int n = 0;
  for (Obj fs : allFilespecs(pdf, names.isDictionary() ? names.getKey("/EmbeddedFiles") : Obj::newNull())) {
    Obj ef = fs.getKey("/EF");
    if (!ef.isDictionary()) continue;
    bool changed = false;
    if (on("names")) {
      if (!fs.getKey("/UF").isString() && fs.getKey("/F").isString()) {
        fs.replaceKey("/UF", Obj::newUnicodeString(fs.getKey("/F").getUTF8Value()));
        changed = true;
      }
      if (!fs.getKey("/F").isString() && fs.getKey("/UF").isString()) {
        fs.replaceKey("/F", Obj::newUnicodeString(fs.getKey("/UF").getUTF8Value()));
        changed = true;
      }
      if (!ef.getKey("/F").isStream() && ef.getKey("/UF").isStream()) {
        ef.replaceKey("/F", ef.getKey("/UF"));
        changed = true;
      }
      if (!ef.getKey("/UF").isStream() && ef.getKey("/F").isStream()) {
        ef.replaceKey("/UF", ef.getKey("/F"));
        changed = true;
      }
    }
    std::string file = fs.getKey("/UF").isString() ? fs.getKey("/UF").getUTF8Value() : fs.getKey("/F").isString() ? fs.getKey("/F").getUTF8Value() : "";
    size_t dot = file.find_last_of('.');
    auto type = types.find(dot == std::string::npos ? "" : lowerAscii(file.substr(dot + 1)));
    for (const char* k : {"/F", "/UF"}) {
      Obj s = ef.getKey(k);
      if (!s.isStream()) continue;
      Obj d = s.getDict();
      if (on("types") && !d.getKey("/Subtype").isName()) {
        d.replaceKey("/Subtype", Obj::newName("/" + (type == types.end() ? std::string("application/octet-stream") : type->second)));
        changed = true;
      }
      if (on("dates")) {
        Obj p = d.getKey("/Params");
        if (!p.isDictionary()) {
          p = Obj::newDictionary();
          d.replaceKey("/Params", p);
        }
        if (!p.getKey("/ModDate").isString()) {
          p.replaceKey("/ModDate", Obj::newString(pdfNow(f.ctx)));
          changed = true;
        }
      }
    }
    if (changed) ++n;
  }
  if (n) f.note("completed the entries of " + countOf(n, "embedded file", "embedded files"));
  else f.fail("no embedded file needed it");
  return true;
}

bool fixStructureRepair(const FixupCtx& f) {
  std::vector<std::string> done;
  repairStructure(f.ctx, fixParamList(f.fix, "what"), done);
  for (const std::string& d : done) f.note(d);
  if (done.empty()) f.fail("the tags need no repair");
  return true;
}

bool fixStructureSetType(const FixupCtx& f) {
  Obj tree = f.ctx.pdf.getRoot().getKey("/StructTreeRoot");
  std::string from = "/" + f.str("from"), to = "/" + f.str("to");
  int n = 0;
  if (tree.isDictionary() && from.size() > 1 && to.size() > 1) {
    std::set<QPDFObjGen> seen;
    walkStruct(tree, seen, 0, [&](Obj e) {
      if (!nameIs(e.getKey("/S"), from)) return;
      e.replaceKey("/S", Obj::newName(to));
      ++n;
    });
  }
  if (n) f.note("changed the type of " + countOf(n, "tag", "tags"));
  else f.fail("no tag has that type");
  return true;
}

bool fixFontRepair(const FixupCtx& f) {
  std::vector<std::string> what = f.fix.id == "font.embed" ? std::vector<std::string>{f.flag("invisible") ? "embed_all" : "embed"}
                                  : f.fix.id == "font.subset" ? std::vector<std::string>{"subset"}
                                  : f.fix.id == "font.unique_names" ? std::vector<std::string>{f.flag("only_clashes") ? "unique_clashes" : "unique"}
                                  : f.fix.id == "font.simple_to_cid" ? std::vector<std::string>{f.str("only") == "all" ? "to_cid" : "to_cid_differences"}
                                                                      : fixParamList(f.fix, "what");
  std::vector<std::string> done, left;
  repairFonts(f.ctx, what, done, left);
  for (const std::string& d : done) f.note(d);
  for (const std::string& l : left) f.ctx.issue("FIX_INCOMPLETE", f.fix.id + ": " + l, false);
  if (done.empty() && left.empty()) f.fail("no font needed it");
  return true;
}

bool fixFontOutline(const FixupCtx& f) {
  std::vector<std::string> done, left;
  if (f.str("only") == "truetype_to_cff" || f.str("only") == "truetype_differences_to_cff") {
    repairFonts(f.ctx, {f.str("only") == "truetype_to_cff" ? "to_cff" : "to_cff_differences"}, done, left);
    for (const std::string& d : done) f.note(d);
    for (const std::string& l : left) f.ctx.issue("FIX_INCOMPLETE", f.fix.id + ": " + l, false);
    if (done.empty() && left.empty()) f.fail("no TrueType font needed it");
    return true;
  }
  repairFonts(f.ctx, {"embed"}, done, left);
  std::set<std::string> kept;
  int n = outlineAllText(f.ctx, f.pages, kept);
  if (n) f.note("drew " + countOf(n, "character", "characters") + " as outlines");
  else if (kept.empty()) f.fail("there is no text to outline");
  for (const std::string& k : kept) f.ctx.issue("FIX_INCOMPLETE", f.fix.id + ": the text in " + k + " could not be drawn as outlines", false);
  return true;
}

bool fixTextCleanGlyphs(const FixupCtx& f) {
  int n = cleanMissingGlyphs(f.ctx, f.flag("only_empty"), f.flag("unnamed_codes"));
  if (n) f.note("removed " + countOf(n, "character", "characters") + " without a glyph; nothing moves on the page");
  else f.fail("no character needed it");
  return true;
}

bool fixTransferApply(const FixupCtx& f) {
  ObjectChange change;
  change.what = ObjectChange::kSet;
  change.all = true;
  change.applyTransfer = true;
  int stuck = 0;
  int n = changeObjectsByRules(f.ctx, f.pages, {}, change, stuck);
  scrubExtGStates(f.ctx, {"/TR", "/TR2"});
  if (n > 0) f.note("worked the transfer curves into the colours of " + countOf(n, "object", "objects"));
  else f.fail("no transfer curve is in use");
  if (stuck) f.ctx.issue("FIX_INCOMPLETE", f.fix.id + ": " + countOf(stuck, "object", "objects") + " could not be changed on its own", false);
  return true;
}
}

FixFn findMoreFix(const std::string& id) {
  static const std::map<std::string, FixFn> table = {
      {"attachment.repair", fixAttachmentRepair},
      {"bleed.scale_pages", fixPageScaleToBleed},
      {"content.send_to_back", fixObjects},
      {"document.compress_objects", fixCompressObjects},
      {"document.discard", fixDiscard},
      {"document.names_to_utf8", fixNamesUtf8},
      {"document.set_version", fixVersion},
      {"font.embed", fixFontRepair},
      {"font.repair", fixFontRepair},
      {"font.simple_to_cid", fixFontRepair},
      {"font.subset", fixFontRepair},
      {"font.to_outlines", fixFontOutline},
      {"font.unique_names", fixFontRepair},
      {"ink.apply_transfer_curves", fixTransferApply},
      {"ink.set_halftone", fixHalftone},
      {"layer.remove", fixLayerRemove},
      {"layer.repair", fixLayerRepair},
      {"link.describe", fixLinkDescribe},
      {"link.from_launch", fixLaunchToLink},
      {"metadata.rebuild", fixMetadataRebuild},
      {"metadata.set_property", fixMetadataSet},
      {"objects.remove", fixObjects},
      {"objects.set", fixObjects},
      {"page.insert", fixPageInsert},
      {"page.nest_boxes", fixPageNestBoxes},
      {"page.outline_boxes", fixPageOutline},
      {"page.remove", fixPageRemove},
      {"page.remove_empty", fixPageRemove},
      {"page.scale_content", fixPageScaleContent},
      {"page.set_user_unit", fixPageUserUnit},
      {"page.size_box", fixPageSizeBox},
      {"spot.set_look", fixSpotLook},
      {"spot.to_process", fixSpotToProcess},
      {"structure.repair", fixStructureRepair},
      {"structure.set_type", fixStructureSetType},
      {"text.remove_missing_glyphs", fixTextCleanGlyphs},
  };
  if (id == "content.bring_to_front.check") return fixObjects;
  auto it = table.find(id);
  return it != table.end() ? it->second : findPressFix(id) ? findPressFix(id) : findImageFix(id);
}
}
