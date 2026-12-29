#include "xmpedit.hh"

#include <algorithm>
#include <cctype>
#include <set>

#include "fixup.hh"
#include "util.hh"

namespace pdfa {
std::string pdfaXmpProblem(const std::string& packet, int part, char conf, const std::string* mainPacket);
std::string printXmpProblem(const std::string& raw, const std::string& xVersion, const std::string& vtVersion,
                            bool pdf20, bool objectLevel, const std::string& eVersion);

namespace {
const std::string kRdf = "http://www.w3.org/1999/02/22-rdf-syntax-ns#";
const std::string kDc = "http://purl.org/dc/elements/1.1/";
const std::string kXmp = "http://ns.adobe.com/xap/1.0/";
const std::string kPdf = "http://ns.adobe.com/pdf/1.3/";

std::string unescaped(const std::string& in) {
  static const std::map<std::string, char> named = {{"lt", '<'}, {"gt", '>'}, {"amp", '&'}, {"quot", '"'}, {"apos", '\''}};
  std::string out;
  for (size_t i = 0; i < in.size(); ++i) {
    size_t end = in[i] == '&' ? in.find(';', i) : std::string::npos;
    if (end == std::string::npos || end - i > 10) {
      out += in[i];
      continue;
    }
    std::string e = in.substr(i + 1, end - i - 1);
    auto it = named.find(e);
    if (it != named.end()) {
      out += it->second;
    } else if (e.size() > 1 && e[0] == '#') {
      long v = e[1] == 'x' ? std::strtol(e.c_str() + 2, nullptr, 16) : std::strtol(e.c_str() + 1, nullptr, 10);
      if (v <= 0 || v > 0x10FFFF) return in;
      unsigned u = static_cast<unsigned>(v);
      if (u < 0x80) {
        out += static_cast<char>(u);
      } else if (u < 0x800) {
        out += static_cast<char>(0xC0 | (u >> 6));
        out += static_cast<char>(0x80 | (u & 63));
      } else if (u < 0x10000) {
        out += static_cast<char>(0xE0 | (u >> 12));
        out += static_cast<char>(0x80 | ((u >> 6) & 63));
        out += static_cast<char>(0x80 | (u & 63));
      } else {
        out += static_cast<char>(0xF0 | (u >> 18));
        out += static_cast<char>(0x80 | ((u >> 12) & 63));
        out += static_cast<char>(0x80 | ((u >> 6) & 63));
        out += static_cast<char>(0x80 | (u & 63));
      }
    } else {
      out += in.substr(i, end - i + 1);
    }
    i = end;
  }
  return out;
}

bool space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

const char* containerFor(const std::string& ns, const std::string& name) {
  if (ns == kDc) {
    if (name == "title" || name == "description" || name == "rights") return "Alt";
    if (name == "creator" || name == "date") return "Seq";
    static const std::set<std::string> bags = {"subject", "language", "publisher", "contributor", "relation", "type"};
    if (bags.count(name)) return "Bag";
  }
  return ns == kXmp + "rights/" && name == "UsageTerms" ? "Alt" : nullptr;
}

const std::string& emptyPacket() {
  static const std::string text =
      "<?xpacket begin=\"\xEF\xBB\xBF\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?>\n<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">\n"
      "<rdf:RDF xmlns:rdf=\"" + kRdf + "\">\n</rdf:RDF>\n</x:xmpmeta>\n" + std::string(2000, ' ') + "\n<?xpacket end=\"w\"?>";
  return text;
}

QPDFObjectHandle metadataStream(QPDF& pdf, const std::string& text) {
  QPDFObjectHandle s = QPDFObjectHandle::newStream(&pdf, text);
  s.getDict().replaceKey("/Type", QPDFObjectHandle::newName("/Metadata"));
  s.getDict().replaceKey("/Subtype", QPDFObjectHandle::newName("/XML"));
  s = pdf.makeIndirectObject(s);
  pdf.getRoot().replaceKey("/Metadata", s);
  return s;
}

struct InfoField {
  const char* key;
  const std::string& ns;
  const char* prefix;
  const char* name;
};
const InfoField kInfoFields[] = {{"Title", kDc, "dc", "title"}, {"Author", kDc, "dc", "creator"}, {"Subject", kDc, "dc", "description"},
                                 {"Keywords", kPdf, "pdf", "Keywords"}, {"Creator", kXmp, "xmp", "CreatorTool"},
                                 {"Producer", kPdf, "pdf", "Producer"}, {"CreationDate", kXmp, "xmp", "CreateDate"},
                                 {"ModDate", kXmp, "xmp", "ModifyDate"}, {"Trapped", kPdf, "pdf", "Trapped"}};
}

XmpPacket::XmpPacket(QPDFObjectHandle stream) : stream_(stream) {
  try {
    auto b = stream.getStreamData(qpdf_dl_all);
    text_.assign(reinterpret_cast<const char*>(b->getBuffer()), b->getSize());
  } catch (...) {
    return;
  }
  if (text_.size() > 3) {
    unsigned char a = static_cast<unsigned char>(text_[0]), c = static_cast<unsigned char>(text_[1]);
    bool big = (a == 0xFE && c == 0xFF) || (a == 0 && c == '<'), little = (a == 0xFF && c == 0xFE) || (a == '<' && c == 0);
    if (big || little) {
      std::string wide = a == 0 || a == '<' ? "\xFE\xFF" : "";
      if (little) {
        for (size_t i = 0; i + 1 < text_.size(); i += 2) {
          wide += text_[i + 1];
          wide += text_[i];
        }
      } else {
        wide += text_;
      }
      text_ = QPDFObjectHandle::newString(wide).getUTF8Value();
    }
  }
  parse();
}

void XmpPacket::parse() {
  items_.clear();
  ok_ = false;
  std::vector<int> open;
  std::vector<std::map<std::string, std::string>> scopes{{{"xml", "http://www.w3.org/XML/1998/namespace"}}};
  bool rdf = false;
  auto resolve = [&](const std::string& q, bool attr, std::string& ns, std::string& name, std::string& prefix) {
    size_t colon = q.find(':');
    prefix = colon == std::string::npos ? "" : q.substr(0, colon);
    name = colon == std::string::npos ? q : q.substr(colon + 1);
    ns.clear();
    if (attr && prefix.empty()) return;
    auto it = scopes.back().find(prefix);
    if (it != scopes.back().end()) ns = it->second;
  };
  size_t i = 0, n = text_.size();
  while ((i = text_.find('<', i)) != std::string::npos) {
    if (text_.compare(i, 4, "<!--") == 0 || text_.compare(i, 9, "<![CDATA[") == 0 || text_.compare(i, 2, "<?") == 0) {
      const char* end = text_[i + 1] == '?' ? "?>" : text_[i + 2] == '-' ? "-->" : "]]>";
      size_t e = text_.find(end, i + 2);
      if (e == std::string::npos) return;
      i = e + 2;
      continue;
    }
    if (text_.compare(i, 2, "<!") == 0) return;
    size_t from = i++;
    bool closing = i < n && text_[i] == '/';
    if (closing) ++i;
    size_t b = i;
    while (i < n && !space(text_[i]) && text_[i] != '>' && text_[i] != '/') ++i;
    std::string q = text_.substr(b, i - b);
    if (q.empty()) return;
    if (closing) {
      size_t e = text_.find('>', i);
      if (e == std::string::npos || open.empty()) return;
      Item& it = items_[static_cast<size_t>(open.back())];
      if (q != (it.prefix.empty() ? it.name : it.prefix + ":" + it.name)) return;
      it.innerEnd = from;
      it.to = e + 1;
      open.pop_back();
      scopes.pop_back();
      i = e + 1;
      continue;
    }
    Item it;
    it.from = from;
    it.parent = open.empty() ? -1 : open.back();
    std::vector<std::pair<std::string, Attr>> attrs;
    bool self = false;
    scopes.push_back(scopes.back());
    for (;;) {
      size_t gap = i;
      while (i < n && space(text_[i])) ++i;
      if (i >= n) return;
      if (text_[i] == '/') {
        self = true;
        ++i;
        continue;
      }
      if (text_[i] == '>') break;
      size_t nb = i;
      while (i < n && !space(text_[i]) && text_[i] != '=') ++i;
      std::string an = text_.substr(nb, i - nb);
      while (i < n && space(text_[i])) ++i;
      if (i >= n || text_[i] != '=') return;
      ++i;
      while (i < n && space(text_[i])) ++i;
      if (i >= n || (text_[i] != '"' && text_[i] != '\'')) return;
      size_t end = text_.find(text_[i], i + 1);
      if (end == std::string::npos) return;
      Attr a;
      a.value = unescaped(text_.substr(i + 1, end - i - 1));
      a.from = gap;
      a.to = i = end + 1;
      if (an == "xmlns") scopes.back()[""] = a.value;
      else if (an.rfind("xmlns:", 0) == 0) scopes.back()[an.substr(6)] = a.value;
      else attrs.push_back({an, a});
    }
    it.inner = ++i;
    resolve(q, false, it.ns, it.name, it.prefix);
    for (auto& [an, a] : attrs) {
      std::string prefix;
      resolve(an, true, a.ns, a.name, prefix);
      it.attrs.push_back(a);
    }
    rdf = rdf || (it.ns == kRdf && it.name == "RDF");
    if (self) {
      it.innerEnd = it.inner;
      it.to = it.inner;
      scopes.pop_back();
    } else {
      open.push_back(static_cast<int>(items_.size()));
    }
    items_.push_back(it);
  }
  ok_ = open.empty() && rdf;
}

bool XmpPacket::isDescription(int i) const {
  if (i < 0) return false;
  const Item& d = items_[static_cast<size_t>(i)];
  if (d.ns != kRdf || d.name != "Description" || d.parent < 0) return false;
  const Item& p = items_[static_cast<size_t>(d.parent)];
  return p.ns == kRdf && p.name == "RDF";
}

std::string XmpPacket::value(const std::string& ns, const std::string& name) const {
  for (size_t i = 0; i < items_.size(); ++i) {
    const Item& it = items_[i];
    if (isDescription(static_cast<int>(i))) {
      for (const Attr& a : it.attrs) {
        if (a.ns == ns && a.name == name) return a.value;
      }
    }
    if (it.ns != ns || it.name != name || !isDescription(it.parent)) continue;
    size_t from = it.inner, to = it.innerEnd;
    for (size_t k = i + 1; k < items_.size() && items_[k].from < it.innerEnd; ++k) {
      if (items_[k].ns == kRdf && items_[k].name == "li") {
        from = items_[k].inner;
        to = items_[k].innerEnd;
        break;
      }
    }
    std::string raw = text_.substr(from, to - from);
    size_t b = raw.find_first_not_of(" \t\r\n"), e = raw.find_last_not_of(" \t\r\n");
    raw = b == std::string::npos ? "" : raw.substr(b, e - b + 1);
    return raw.find('<') == std::string::npos ? unescaped(raw) : "";
  }
  return "";
}

bool XmpPacket::remove(const std::string& ns, const std::string& name) {
  if (!ok_) return false;
  std::vector<std::pair<size_t, size_t>> cuts;
  for (size_t i = 0; i < items_.size(); ++i) {
    const Item& it = items_[i];
    if (isDescription(static_cast<int>(i))) {
      for (const Attr& a : it.attrs) {
        if (a.ns == ns && a.name == name) cuts.push_back({a.from, a.to});
      }
    } else if (it.ns == ns && it.name == name && isDescription(it.parent)) {
      cuts.push_back({it.from, it.to});
    }
  }
  for (auto c = cuts.rbegin(); c != cuts.rend(); ++c) text_.erase(c->first, c->second - c->first);
  if (!cuts.empty()) parse();
  return !cuts.empty();
}

void XmpPacket::set(const std::string& ns, const std::string& prefix, const std::string& name, const std::string& value) {
  auto plain = [](const std::string& s) {
    return !s.empty() && !std::isdigit(static_cast<unsigned char>(s[0])) && s[0] != '-' && s[0] != '.' &&
           std::all_of(s.begin(), s.end(), [](unsigned char c) { return c > 127 || std::isalnum(c) || c == '_' || c == '-' || c == '.'; });
  };
  if (!plain(name) || !plain(prefix)) return;
  remove(ns, name);
  if (!ok_ || value.empty()) return;
  const Item* rdf = nullptr;
  std::string about;
  for (size_t i = 0; i < items_.size(); ++i) {
    if (!rdf && items_[i].ns == kRdf && items_[i].name == "RDF") rdf = &items_[i];
    if (!isDescription(static_cast<int>(i)) || !about.empty()) continue;
    for (const Attr& a : items_[i].attrs) {
      if (a.name == "about") about = a.value;
    }
  }
  std::string r = rdf->prefix.empty() ? "" : rdf->prefix + ":", tag = prefix + ":" + name, body = xmlEscape(value);
  if (const char* list = containerFor(ns, name)) {
    std::string l = list;
    body = "<rdf:" + l + "><rdf:li" + (l == "Alt" ? " xml:lang=\"x-default\"" : "") + ">" + body + "</rdf:li></rdf:" + l + ">";
  }
  std::string add = "<rdf:Description xmlns:rdf=\"" + kRdf + "\" rdf:about=\"" + xmlEscape(about) + "\" xmlns:" + prefix + "=\"" +
                    xmlEscape(ns) + "\"><" + tag + ">" + body + "</" + tag + "></rdf:Description>\n";
  if (rdf->innerEnd == rdf->inner && text_[rdf->to - 2] == '/') {
    text_.replace(rdf->to - 2, 2, ">" + add + "</" + r + "RDF>");
  } else {
    text_.insert(rdf->innerEnd, add);
  }
  parse();
}

void XmpPacket::store() {
  if (stream_.isInitialized() && stream_.isStream())
    stream_.replaceStreamData(text_, QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull());
}

void setXmpProperty(QPDF& pdf, const std::string& ns, const std::string& prefix, const std::string& name, const std::string& value) {
  QPDFObjectHandle md = pdf.getRoot().getKey("/Metadata");
  if (md.isStream()) {
    XmpPacket p(md);
    if (p.ok()) {
      p.set(ns, prefix, name, value);
      p.store();
      return;
    }
  }
  XmpPacket fresh(metadataStream(pdf, emptyPacket()));
  fresh.set(ns, prefix, name, value);
  fresh.store();
}

void infoToXmp(QPDF& pdf, const std::string& key, const std::string& value) {
  if (!pdf.getRoot().getKey("/Metadata").isStream()) return;
  for (const InfoField& f : kInfoFields) {
    if (key != f.key) continue;
    std::string v = value;
    if (key == "CreationDate" || key == "ModDate") {
      if (!pdfDateToIso(value, v)) return;
    }
    setXmpProperty(pdf, f.ns, f.prefix, f.name, v);
    return;
  }
  setXmpProperty(pdf, "http://ns.adobe.com/pdfx/1.3/", "pdfx", key, value);
}

int rebuildMetadata(Ctx& ctx, const std::string& rules, bool onlyIfInvalid, std::string& why) {
  bool print = rules.rfind("pdfx", 0) == 0;
  int part = print || rules.empty() ? 0 : std::atoi(rules.c_str() + 4);
  auto problem = [&](const std::string& packet, const std::string* main) {
    if (print) return printXmpProblem(packet, "", "", rules == "pdfx6", main != nullptr, "");
    return pdfaXmpProblem(packet, part, 'B', main);
  };
  QPDF& pdf = ctx.pdf;
  QPDFObjectHandle root = pdf.getRoot(), md = root.getKey("/Metadata"), info = pdf.getTrailer().getKey("/Info");
  static const struct {
    const char *ns, *prefix;
    std::vector<const char*> names;
  } claims[] = {{"http://www.aiim.org/pdfa/ns/id/", "pdfaid", {"part", "conformance", "rev", "amd"}},
                {"http://www.npes.org/pdfx/ns/id/", "pdfxid", {"GTS_PDFXVersion"}},
                {"http://www.aiim.org/pdfua/ns/id/", "pdfuaid", {"part", "rev", "amd"}},
                {"http://www.npes.org/pdfvt/ns/id/", "pdfvtid", {"GTS_PDFVTVersion", "GTS_PDFVTModDate"}},
                {"http://www.aiim.org/pdfe/ns/id/", "pdfe", {"ISO_PDFEVersion"}}};
  XmpPacket old = md.isStream() ? XmpPacket(md) : XmpPacket(std::string());
  int n = 0;
  if (!old.ok()) {
    why = md.isStream() ? "it could not be read" : "there was none";
  } else {
    XmpPacket probe(old.text());
    if (!print && probe.value(claims[0].ns, "part").empty()) {
      probe.set(claims[0].ns, "pdfaid", "part", std::to_string(part));
      if (part < 4) probe.set(claims[0].ns, "pdfaid", "conformance", "B");
    }
    why = problem(probe.text(), nullptr);
  }
  if (!onlyIfInvalid || !why.empty()) {
    XmpPacket now(metadataStream(pdf, emptyPacket()));
    for (const auto& c : claims) {
      for (const char* name : c.names) now.set(c.ns, c.prefix, name, old.value(c.ns, name));
    }
    now.set(kDc, "dc", "format", "application/pdf");
    for (const InfoField& f : kInfoFields) {
      QPDFObjectHandle v = info.isDictionary() ? info.getKey(std::string("/") + f.key) : QPDFObjectHandle::newNull();
      std::string text = v.isString() ? v.getUTF8Value() : v.isName() ? v.getName().substr(1) : "";
      std::string key = f.key;
      if (key == "CreationDate" || key == "ModDate") {
        std::string iso;
        text = pdfDateToIso(text, iso) ? iso : "";
      }
      now.set(f.ns, f.prefix, f.name, text.empty() ? old.value(f.ns, f.name) : text);
    }
    now.store();
    ++n;
  }
  std::string main = XmpPacket(root.getKey("/Metadata")).text();
  for (QPDFObjectHandle o : pdf.getAllObjects()) {
    QPDFObjectHandle d = o.isStream() ? o.getDict() : o;
    if (!d.isDictionary() || o.getObjGen() == root.getObjGen() || !d.getKey("/Metadata").isStream()) continue;
    XmpPacket p(d.getKey("/Metadata"));
    if (p.ok() && problem(p.text(), &main).empty()) continue;
    d.removeKey("/Metadata");
    ++n;
  }
  return n;
}
}
