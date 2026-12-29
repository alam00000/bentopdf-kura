#include <hb-subset.h>

#include <regex>

namespace pdfa {
namespace {
std::vector<QPDFObjectHandle> documentFonts(Ctx& ctx, bool everyLook) {
  std::vector<QPDFObjectHandle> fonts;
  Visited visited;
  for (auto& ph : QPDFPageDocumentHelper(ctx.pdf).getAllPages()) {
    if (!everyLook) collectFonts(ctx, ph.getAttribute("/Resources", false), visited, fonts);
    QPDFObjectHandle annots = ph.getObjectHandle().getKey("/Annots");
    for (int i = 0; annots.isArray() && i < annots.getArrayNItems(); ++i) {
      QPDFObjectHandle a = annots.getArrayItem(i);
      if (!a.isDictionary()) continue;
      if (!everyLook) {
        for (QPDFObjectHandle s : normalAppearanceStreams(a)) collectFonts(ctx, s.getDict().getKey("/Resources"), visited, fonts);
        continue;
      }
      QPDFObjectHandle ap = a.getKey("/AP");
      for (const char* k : {"/R", "/D"}) {
        QPDFObjectHandle look = ap.isDictionary() ? ap.getKey(k) : QPDFObjectHandle::newNull();
        if (look.isStream()) collectFonts(ctx, look.getDict().getKey("/Resources"), visited, fonts);
        if (look.isStream() || !look.isDictionary()) continue;
        for (const std::string& state : look.getKeys())
          if (look.getKey(state).isStream()) collectFonts(ctx, look.getKey(state).getDict().getKey("/Resources"), visited, fonts);
      }
    }
  }
  if (everyLook) {
    QPDFObjectHandle form = ctx.pdf.getRoot().getKey("/AcroForm");
    if (form.isDictionary()) collectFonts(ctx, form.getKey("/DR"), visited, fonts);
  }
  return fonts;
}

void shareDirectFonts(Ctx& ctx) {
  std::function<void(QPDFObjectHandle, int)> walk = [&](QPDFObjectHandle o, int depth) {
    if (o.isStream()) o = o.getDict();
    if (depth > 64 || (!o.isDictionary() && !o.isArray())) return;
    if (o.isArray()) {
      for (int i = 0; i < o.getArrayNItems(); ++i)
        if (!o.getArrayItem(i).isIndirect()) walk(o.getArrayItem(i), depth + 1);
      return;
    }
    QPDFObjectHandle list = o.getKey("/Font");
    for (const std::string& k : list.isDictionary() ? list.getKeys() : std::set<std::string>()) {
      QPDFObjectHandle f = list.getKey(k);
      if (f.isDictionary() && !f.isIndirect()) list.replaceKey(k, ctx.pdf.makeIndirectObject(f));
    }
    for (const std::string& k : o.getKeys())
      if (!o.getKey(k).isIndirect()) walk(o.getKey(k), depth + 1);
  };
  for (QPDFObjectHandle o : ctx.pdf.getAllObjects()) walk(o, 0);
}

QPDFObjectHandle descendantOf(QPDFObjectHandle font) {
  QPDFObjectHandle df = font.getKey("/DescendantFonts");
  return df.isArray() && df.getArrayNItems() == 1 && df.getArrayItem(0).isDictionary() ? df.getArrayItem(0) : QPDFObjectHandle::newNull();
}

QPDFObjectHandle descriptorOf(QPDFObjectHandle font) {
  if (!nameIs(font.getKey("/Subtype"), "/Type0")) return font.getKey("/FontDescriptor");
  QPDFObjectHandle cid = descendantOf(font);
  return cid.isDictionary() ? cid.getKey("/FontDescriptor") : QPDFObjectHandle::newNull();
}

bool predefinedCMap(QPDFObjectHandle enc) {
  static const std::regex known(
      "/(GB-EUC|GBpc-EUC|GBKp?-EUC|GBK2K|UniGB-.+|B5pc|HK.*-B5|ETen-B5|ETenms-B5|CNS[12]?-(EUC|H|V)|UniCNS-.+|"
      "83pv-RKSJ|90msp?-RKSJ|90pv-RKSJ|Add(-RKSJ)?|EUC|Ext(-RKSJ)?|H|V|RKSJ|UniJIS.*-.+|KSC-(EUC|Johab)|KSC|KSCms-UHC(-HW)?|"
      "KSCpc-EUC|UniKS-.+)(-[HV])?");
  return enc.isName() && std::regex_match(enc.getName(), known);
}

bool isSymbolic(QPDFObjectHandle fd) {
  return fd.isDictionary() && (static_cast<long long>(numOf(fd.getKey("/Flags"), 0)) & 4) != 0;
}

std::string plainName(const std::string& base) {
  std::string bare = base.empty() ? base : base.substr(1);
  return isSubsetName(base) ? bare.substr(7) : bare;
}

void renameFont(QPDFObjectHandle font, const std::string& name) {
  QPDFObjectHandle value = QPDFObjectHandle::newName("/" + name);
  bool composite = nameIs(font.getKey("/Subtype"), "/Type0");
  QPDFObjectHandle cid = composite ? descendantOf(font) : QPDFObjectHandle::newNull();
  QPDFObjectHandle fd = descriptorOf(font);
  if (cid.isDictionary()) {
    cid.replaceKey("/BaseFont", value);
    QPDFObjectHandle enc = font.getKey("/Encoding");
    if (nameIs(cid.getKey("/Subtype"), "/CIDFontType0") && enc.isName()) {
      font.replaceKey("/BaseFont", QPDFObjectHandle::newName("/" + name + "-" + enc.getName().substr(1)));
    } else {
      font.replaceKey("/BaseFont", value);
    }
  } else {
    font.replaceKey("/BaseFont", value);
  }
  if (fd.isDictionary()) fd.replaceKey("/FontName", value);
}

std::vector<FT_UInt> glyphsOfCodes(FtFace& face, QPDFObjectHandle font) {
  bool symbolic = isSymbolic(font.getKey("/FontDescriptor"));
  bool tt = nameIs(font.getKey("/Subtype"), "/TrueType");
  SimpleEncoding enc = readEncoding(font, symbolic);
  std::vector<FT_UInt> out(256, 0);
  FT_Face f = face.face;
  FT_ULong cmapLength = 0;
  bool bare = tt && (symbolic || font.getKey("/Encoding").isNull()) && FT_IS_SFNT(f) && !findCmap(f, 3, 0) && !findCmap(f, 1, 0) && !findCmap(f, 3, 1);
  if (bare && f->num_charmaps && !FT_Load_Sfnt_Table(f, FT_MAKE_TAG('c', 'm', 'a', 'p'), 0, nullptr, &cmapLength)) FT_Set_Charmap(f, f->charmaps[0]);
  else if (bare) FT_Set_Charmap(f, nullptr);
  for (int c = 0; c < 256; ++c) {
    if (bare) {
      out[c] = f->charmap ? FT_Get_Char_Index(f, static_cast<FT_ULong>(c)) : 0;
      if (!out[c] && c < f->num_glyphs) out[c] = static_cast<FT_UInt>(c);
      continue;
    }
    bool present = false;
    out[c] = tt ? strictTrueTypeGid(face.face, c, font, symbolic, present) : 0;
    if (!out[c]) out[c] = resolveSimpleGid(face, c, enc, symbolic);
  }
  return out;
}

bool drawsTheSame(FtLib& lib, QPDFObjectHandle font, const std::string& encoding, int flag) {
  FtFace face;
  QPDFObjectHandle fd = font.getKey("/FontDescriptor");
  if (!fd.isDictionary() || !loadFace(lib, fontFileStream(fd), face)) return true;
  QPDFObjectHandle other = font.shallowCopy(), otherFd = fd.shallowCopy();
  long long flags = static_cast<long long>(numOf(fd.getKey("/Flags"), 0));
  otherFd.replaceKey("/Flags", QPDFObjectHandle::newInteger((flags & ~36LL) | flag));
  other.replaceKey("/FontDescriptor", otherFd);
  other.replaceKey("/Encoding", QPDFObjectHandle::newName(encoding));
  std::vector<FT_UInt> before = glyphsOfCodes(face, font), after = glyphsOfCodes(face, other);
  for (int c = 0; c < 256; ++c) {
    if (before[c] && before[c] != after[c]) return false;
  }
  return true;
}

bool keepGlyphs(Ctx& ctx, FtLib& lib, QPDFObjectHandle font) {
  FtFace face;
  QPDFObjectHandle program = fontFileStream(font.getKey("/FontDescriptor"));
  if (!program.isStream() || !loadFace(lib, program, face)) return false;
  const std::string& data = face.data;
  if (data.size() < 12 || data.compare(0, 4, "OTTO") == 0 || data.compare(0, 4, "ttcf") == 0) return false;
  std::vector<FT_UInt> glyphs = glyphsOfCodes(face, font);
  if (std::none_of(glyphs.begin(), glyphs.end(), [](FT_UInt g) { return g != 0; })) return false;
  std::map<std::string, std::string> tables;
  for (unsigned i = 0, n = be16(data, 4); i < n && 28u + 16u * i <= data.size(); ++i) {
    size_t rec = 12 + 16u * i;
    uint32_t off = be32(data, rec + 8), len = be32(data, rec + 12);
    if (off > data.size() || len > data.size() - off) return false;
    tables[data.substr(rec, 4)] = data.substr(off, len);
  }
  if (!tables.count("glyf") || !tables.count("head") || tables["head"].size() < 12) return false;
  ensureSimpleToUnicode(ctx, lib, font, true);
  std::string map;
  auto add = [&](std::initializer_list<unsigned> vs) {
    for (unsigned v : vs) {
      map += static_cast<char>(v >> 8);
      map += static_cast<char>(v & 0xFF);
    }
  };
  add({0, 1, 3, 0, 0, 12, 4, 544, 0, 4, 4, 1, 0, 0xF0FF, 0xFFFF, 0, 0xF000, 0xFFFF, 0, 1, 4, 0});
  for (FT_UInt g : glyphs) add({g});
  tables["cmap"] = map;
  put32(tables["head"], 8, 0);
  unsigned n = static_cast<unsigned>(tables.size()), top = 1, bits = 0;
  for (; top * 2 <= n; top *= 2) ++bits;
  std::string out(12 + 16u * n, '\0');
  out.replace(0, 4, data, 0, 4);
  put16(out, 4, static_cast<uint16_t>(n));
  put16(out, 6, static_cast<uint16_t>(top * 16));
  put16(out, 8, static_cast<uint16_t>(bits));
  put16(out, 10, static_cast<uint16_t>((n - top) * 16));
  size_t rec = 12, head = 0;
  for (const auto& [tag, body] : tables) {
    out.replace(rec, 4, tag);
    put32(out, rec + 4, tableSum(body));
    put32(out, rec + 8, static_cast<uint32_t>(out.size()));
    put32(out, rec + 12, static_cast<uint32_t>(body.size()));
    if (tag == "head") head = out.size();
    out += body;
    out.resize((out.size() + 3) & ~size_t(3), '\0');
    rec += 16;
  }
  put32(out, head + 8, 0xB1B0AFBAu - tableSum(out));
  QPDFObjectHandle fresh = QPDFObjectHandle::newStream(&ctx.pdf, out);
  fresh.getDict().replaceKey("/Length1", QPDFObjectHandle::newInteger(static_cast<long long>(out.size())));
  QPDFObjectHandle fd = font.getKey("/FontDescriptor").shallowCopy();
  fd.replaceKey("/Flags", QPDFObjectHandle::newInteger((static_cast<long long>(numOf(fd.getKey("/Flags"), 0)) & ~32LL) | 4));
  fd.replaceKey("/FontFile2", ctx.pdf.makeIndirectObject(fresh));
  font.replaceKey("/FontDescriptor", ctx.pdf.makeIndirectObject(fd));
  font.removeKey("/Encoding");
  ctx.issue("FONT_CMAP_ADDED", "gave " + nameOf(font.getKey("/BaseFont")) + " a character map that keeps every character on the glyph it shows", true);
  return true;
}

bool needsOwnCharacterMap(FtLib& lib, QPDFObjectHandle font) {
  FtFace face;
  QPDFObjectHandle fd = font.getKey("/FontDescriptor"), enc = font.getKey("/Encoding");
  if (!fd.isDictionary() || !loadFace(lib, fontFileStream(fd), face)) return false;
  FT_Face f = face.face;
  for (int i = 0; i < f->num_charmaps; ++i) {
    FT_Long format = FT_Get_CMap_Format(f->charmaps[i]);
    bool basic = f->charmaps[i]->platform_id == 1 || (f->charmaps[i]->platform_id == 3 && f->charmaps[i]->encoding_id < 2);
    if (basic && format > 6) return true;
  }
  QPDFObjectHandle diffs = enc.isDictionary() ? enc.getKey("/Differences") : QPDFObjectHandle::newNull();
  if (isSymbolic(fd) || !diffs.isArray()) return false;
  std::vector<FT_UInt> glyphs = glyphsOfCodes(face, font);
  int code = 0;
  for (int i = 0; i < diffs.getArrayNItems(); ++i) {
    QPDFObjectHandle item = diffs.getArrayItem(i);
    if (item.isInteger()) code = static_cast<int>(item.getIntValue());
    if (!item.isName()) continue;
    std::string bare = item.getName().substr(1);
    uint32_t uni = 0;
    bool listed = bare == ".notdef" || (parseUniName(bare, uni) ? !unicodeToAglName(uni).empty() : aglNameToUnicode(bare) != 0);
    if (!listed && code >= 0 && code < 256 && glyphs[static_cast<size_t>(code)]) return true;
    ++code;
  }
  return false;
}

bool usedGlyphs(FtLib&, FtFace& face, QPDFObjectHandle font, const FontUse& use, std::set<uint32_t>& keep) {
  if (!nameIs(font.getKey("/Subtype"), "/Type0")) {
    std::vector<FT_UInt> byCode = glyphsOfCodes(face, font);
    bool symbolic = isSymbolic(font.getKey("/FontDescriptor"));
    SimpleEncoding enc = readEncoding(font, symbolic);
    for (uint32_t c : use.codes) {
      if (c > 255) continue;
      keep.insert(byCode[c]);
      keep.insert(resolveSimpleGid(face, static_cast<int>(c), enc, symbolic));
    }
    return true;
  }
  if (use.cids.empty() && !use.codes.empty()) return false;
  QPDFObjectHandle cid = descendantOf(font);
  if (!cid.isDictionary()) return false;
  if (nameIs(cid.getKey("/Subtype"), "/CIDFontType2")) {
    QPDFObjectHandle map = cid.getKey("/CIDToGIDMap");
    std::string m;
    if (map.isStream()) {
      auto buf = map.getStreamData(qpdf_dl_all);
      m.assign(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
    }
    for (uint32_t c : use.cids) {
      if (!map.isStream()) keep.insert(c);
      else if (c * 2 + 1 < m.size()) keep.insert((static_cast<unsigned char>(m[c * 2]) << 8) | static_cast<unsigned char>(m[c * 2 + 1]));
    }
    return true;
  }
  std::map<uint32_t, uint32_t> glyphOf;
  if (FT_IS_CID_KEYED(face.face)) {
    for (FT_Long g = 0; g < face.face->num_glyphs; ++g) {
      FT_UInt c = 0;
      if (FT_Get_CID_From_Glyph_Index(face.face, static_cast<FT_UInt>(g), &c) == 0) glyphOf[c] = static_cast<uint32_t>(g);
    }
  }
  QPDFObjectHandle map = cid.getKey("/CIDToGIDMap");
  if (map.isStream()) return false;
  for (uint32_t c : use.cids) {
    if (glyphOf.empty()) keep.insert(c);
    else if (glyphOf.count(c)) keep.insert(glyphOf[c]);
  }
  return true;
}

std::string subsetOutlines(const std::string& program, const std::set<uint32_t>& keep, FT_Face ft) {
  bool bare = program.size() > 4 && program[0] == 1;
  hb_blob_t* blob = hb_blob_create(program.data(), static_cast<unsigned>(program.size()), HB_MEMORY_MODE_READONLY, nullptr, nullptr);
  hb_face_t* face = nullptr;
  std::string maxp, head;
  if (bare) {
    maxp.assign(6, '\0');
    put32(maxp, 0, 0x00005000);
    put16(maxp, 4, static_cast<uint16_t>(ft->num_glyphs));
    head.assign(54, '\0');
    put32(head, 0, 0x00010000);
    put32(head, 12, 0x5F0F3CF5);
    put16(head, 18, static_cast<uint16_t>(ft->units_per_EM ? ft->units_per_EM : 1000));
    face = hb_face_builder_create();
    hb_blob_t* mb = hb_blob_create(maxp.data(), 6, HB_MEMORY_MODE_READONLY, nullptr, nullptr);
    hb_blob_t* hd = hb_blob_create(head.data(), 54, HB_MEMORY_MODE_READONLY, nullptr, nullptr);
    hb_face_builder_add_table(face, HB_TAG('C', 'F', 'F', ' '), blob);
    hb_face_builder_add_table(face, HB_TAG('m', 'a', 'x', 'p'), mb);
    hb_face_builder_add_table(face, HB_TAG('h', 'e', 'a', 'd'), hd);
    hb_blob_destroy(mb);
    hb_blob_destroy(hd);
    hb_blob_t* whole = hb_face_reference_blob(face);
    hb_face_destroy(face);
    face = hb_face_create(whole, 0);
    hb_blob_destroy(whole);
  } else {
    face = hb_face_create(blob, 0);
  }
  std::string out;
  hb_subset_input_t* input = hb_subset_input_create_or_fail();
  if (input) {
    hb_set_t* glyphs = hb_subset_input_glyph_set(input);
    hb_set_add(glyphs, 0);
    for (uint32_t g : keep) hb_set_add(glyphs, g);
    hb_subset_input_set_flags(input, HB_SUBSET_FLAGS_RETAIN_GIDS | HB_SUBSET_FLAGS_NOTDEF_OUTLINE | HB_SUBSET_FLAGS_GLYPH_NAMES |
                                         HB_SUBSET_FLAGS_PASSTHROUGH_UNRECOGNIZED);
    if (hb_face_t* small = hb_subset_or_fail(face, input)) {
      hb_blob_t* b = bare ? hb_face_reference_table(small, HB_TAG('C', 'F', 'F', ' ')) : hb_face_reference_blob(small);
      unsigned len = 0;
      const char* d = hb_blob_get_data(b, &len);
      if (d && len) out.assign(d, len);
      hb_blob_destroy(b);
      hb_face_destroy(small);
    }
    hb_subset_input_destroy(input);
  }
  hb_face_destroy(face);
  hb_blob_destroy(blob);
  return out;
}

struct GlyphPath {
  std::string* out;
  long long x = 0, y = 0;
  double upx = 0, upy = 0;
  int width = 0;
  bool started = false;

  static long long fixed(double v) { return llround(v * 65536.0); }

  void number(long long v) {
    if (v % 65536 == 0 && v / 65536 >= -32768 && v / 65536 <= 32767) {
      long long i = v / 65536;
      if (i >= -107 && i <= 107) {
        *out += static_cast<char>(i + 139);
      } else {
        *out += static_cast<char>(28);
        *out += static_cast<char>((i >> 8) & 0xFF);
        *out += static_cast<char>(i & 0xFF);
      }
      return;
    }
    *out += static_cast<char>(255);
    for (int s = 24; s >= 0; s -= 8) *out += static_cast<char>((v >> s) & 0xFF);
  }

  void to(double px, double py) {
    long long nx = fixed(px), ny = fixed(py);
    number(nx - x);
    number(ny - y);
    x = nx;
    y = ny;
    upx = px;
    upy = py;
  }

  static int move(const FT_Vector* p, void* u) {
    GlyphPath& g = *static_cast<GlyphPath*>(u);
    if (!g.started) g.number(static_cast<long long>(g.width) * 65536);
    g.started = true;
    g.to(p->x, p->y);
    *g.out += static_cast<char>(21);
    return 0;
  }
  static int line(const FT_Vector* p, void* u) {
    GlyphPath& g = *static_cast<GlyphPath*>(u);
    g.to(p->x, p->y);
    *g.out += static_cast<char>(5);
    return 0;
  }
  static int conic(const FT_Vector* c, const FT_Vector* p, void* u) {
    GlyphPath& g = *static_cast<GlyphPath*>(u);
    double x0 = g.upx, y0 = g.upy;
    double cx = static_cast<double>(c->x), cy = static_cast<double>(c->y), px = static_cast<double>(p->x), py = static_cast<double>(p->y);
    g.to(x0 + (cx - x0) * 2 / 3, y0 + (cy - y0) * 2 / 3);
    g.to(px + (cx - px) * 2 / 3, py + (cy - py) * 2 / 3);
    g.to(px, py);
    *g.out += static_cast<char>(8);
    return 0;
  }
  static int cubic(const FT_Vector* a, const FT_Vector* b, const FT_Vector* p, void* u) {
    GlyphPath& g = *static_cast<GlyphPath*>(u);
    g.to(a->x, a->y);
    g.to(b->x, b->y);
    g.to(p->x, p->y);
    *g.out += static_cast<char>(8);
    return 0;
  }
};

std::string cffIndex(const std::vector<std::string>& items) {
  std::string out(2, '\0');
  put16(out, 0, static_cast<uint16_t>(items.size()));
  if (items.empty()) return out;
  out += static_cast<char>(4);
  uint32_t at = 1;
  std::string offs, body;
  auto add = [&](uint32_t v) {
    std::string o(4, '\0');
    put32(o, 0, v);
    offs += o;
  };
  add(at);
  for (const std::string& s : items) {
    at += static_cast<uint32_t>(s.size());
    add(at);
    body += s;
  }
  return out + offs + body;
}

std::string cffInt(long long v) {
  std::string s(5, '\0');
  s[0] = 29;
  put32(s, 1, static_cast<uint32_t>(v));
  return s;
}

std::string cffReal(double v) {
  char buf[40];
  std::snprintf(buf, sizeof(buf), "%.10g", v);
  std::string nibbles;
  for (const char* p = buf; *p; ++p) {
    if (*p >= '0' && *p <= '9') nibbles += static_cast<char>(*p - '0');
    else if (*p == '.') nibbles += '\x0a';
    else if (*p == '-') nibbles += '\x0e';
    else if (*p == 'e' && p[1] == '-') {
      nibbles += '\x0c';
      ++p;
    } else if (*p == 'e') {
      nibbles += '\x0b';
    }
  }
  nibbles += '\x0f';
  if (nibbles.size() % 2) nibbles += '\x0f';
  std::string out(1, '\x1e');
  for (size_t i = 0; i < nibbles.size(); i += 2) out += static_cast<char>((nibbles[i] << 4) | nibbles[i + 1]);
  return out;
}

std::string outlinesToCff(FtFace& face, const std::string& name, const std::vector<FT_UInt>& byCode, bool everyGlyph = false) {
  std::map<FT_UInt, std::vector<int>> codesOf;
  for (int c = 0; !everyGlyph && c < 256; ++c)
    if (byCode[c]) codesOf[byCode[c]].push_back(c);
  for (FT_Long g = 1; everyGlyph && g < face.face->num_glyphs; ++g) codesOf[static_cast<FT_UInt>(g)];
  if (codesOf.empty() || codesOf.size() > (everyGlyph ? 65000 : 255)) return std::string();
  std::map<uint32_t, uint32_t> uni = reverseCmap(face.face);
  static const FT_Outline_Funcs funcs = {GlyphPath::move, GlyphPath::line, GlyphPath::conic, GlyphPath::cubic, 0, 0};
  std::vector<std::string> strings, chars;
  std::set<std::string> taken;
  std::string encoding(1, '\0'), charset(1, '\0'), extra;
  encoding += static_cast<char>(codesOf.size());
  HmtxTable hmtx = parseHmtx(face.data);
  double upem = face.face->units_per_EM ? face.face->units_per_EM : 1000.0;
  long long box[4] = {0, 0, 0, 0};
  auto glyph = [&](FT_UInt g) {
    if (FT_Load_Glyph(face.face, g, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP)) return false;
    std::string cs;
    GlyphPath path;
    path.out = &cs;
    path.width = static_cast<int>(llround(std::max(0.0, programAdvance(face, hmtx, g, upem)) * upem / 1000.0));
    if (FT_Outline_Decompose(&face.face->glyph->outline, &funcs, &path)) return false;
    if (!path.started) path.number(static_cast<long long>(path.width) * 65536);
    cs += static_cast<char>(14);
    chars.push_back(cs);
    FT_BBox b;
    FT_Outline_Get_CBox(&face.face->glyph->outline, &b);
    box[0] = std::min<long long>(box[0], b.xMin);
    box[1] = std::min<long long>(box[1], b.yMin);
    box[2] = std::max<long long>(box[2], b.xMax);
    box[3] = std::max<long long>(box[3], b.yMax);
    return true;
  };
  if (!glyph(0)) return std::string();
  int supplements = 0;
  for (const auto& kv : codesOf) {
    if (!glyph(kv.first)) return std::string();
    uint32_t u = uni.count(kv.first) ? uni[kv.first] : 0;
    char gname[32];
    std::string n = u ? unicodeToAglName(u) : std::string();
    if (n.empty() || taken.count(n)) {
      if (u && u <= 0xFFFF) std::snprintf(gname, sizeof(gname), "uni%04X", u);
      else std::snprintf(gname, sizeof(gname), "g%u", kv.first);
      n = gname;
    }
    while (!taken.insert(n).second) n += "x";
    unsigned sid = 391 + static_cast<unsigned>(strings.size());
    strings.push_back(n);
    charset += static_cast<char>(sid >> 8);
    charset += static_cast<char>(sid & 0xFF);
    if (everyGlyph) continue;
    encoding += static_cast<char>(kv.second[0]);
    for (size_t i = 1; i < kv.second.size() && supplements < 255; ++i, ++supplements) {
      extra += static_cast<char>(kv.second[i]);
      extra += static_cast<char>(sid >> 8);
      extra += static_cast<char>(sid & 0xFF);
    }
  }
  if (supplements) {
    encoding[0] = static_cast<char>(0x80);
    encoding += static_cast<char>(supplements);
    encoding += extra;
  }
  if (everyGlyph) encoding.clear();
  std::string priv = cffInt(0) + static_cast<char>(20) + cffInt(0) + static_cast<char>(21);
  std::string start("\x01\x00\x04\x04", 4);
  start += cffIndex({name});
  std::string stringIndex = cffIndex(strings), globals = cffIndex({}), charIndex = cffIndex(chars);
  auto top = [&](long long enc, long long set, long long cs, long long pv) {
    std::string d;
    if (upem != 1000.0) {
      d += cffReal(1.0 / upem) + cffReal(0) + cffReal(0) + cffReal(1.0 / upem) + cffReal(0) + cffReal(0);
      d += static_cast<char>(12);
      d += static_cast<char>(7);
    }
    for (long long v : box) d += cffInt(v);
    d += static_cast<char>(5);
    d += cffInt(set) + static_cast<char>(15) + cffInt(everyGlyph ? 0 : enc) + static_cast<char>(16) + cffInt(cs) + static_cast<char>(17);
    d += cffInt(static_cast<long long>(priv.size())) + cffInt(pv) + static_cast<char>(18);
    return cffIndex({d});
  };
  long long at = static_cast<long long>(start.size() + top(0, 0, 0, 0).size() + stringIndex.size() + globals.size());
  long long encAt = at, setAt = encAt + static_cast<long long>(encoding.size());
  long long csAt = setAt + static_cast<long long>(charset.size()), pvAt = csAt + static_cast<long long>(charIndex.size());
  return start + top(encAt, setAt, csAt, pvAt) + stringIndex + globals + encoding + charset + charIndex + priv;
}

QPDFObjectHandle oneByteCMap(Ctx& ctx) {
  std::string body =
      "%!PS-Adobe-3.0 Resource-CMap\n/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
      "/CIDSystemInfo 3 dict dup begin\n  /Registry (Adobe) def\n  /Ordering (Identity) def\n  /Supplement 0 def\nend def\n"
      "/CMapName /OneByteIdentity def\n/CMapType 1 def\n/WMode 0 def\n"
      "1 begincodespacerange\n<00> <FF>\nendcodespacerange\n1 begincidrange\n<00> <FF> 0\nendcidrange\n"
      "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";
  QPDFObjectHandle s = QPDFObjectHandle::newStream(&ctx.pdf, body);
  s.getDict().replaceKey("/Type", QPDFObjectHandle::newName("/CMap"));
  s.getDict().replaceKey("/CMapName", QPDFObjectHandle::newName("/OneByteIdentity"));
  s.getDict().replaceKey("/CIDSystemInfo", QPDFObjectHandle::parse("<< /Registry (Adobe) /Ordering (Identity) /Supplement 0 >>"));
  s.getDict().replaceKey("/WMode", QPDFObjectHandle::newInteger(0));
  return ctx.pdf.makeIndirectObject(s);
}

QPDFObjectHandle ownDescriptor(Ctx& ctx, QPDFObjectHandle font) {
  QPDFObjectHandle fd = ctx.pdf.makeIndirectObject(font.getKey("/FontDescriptor").shallowCopy());
  font.replaceKey("/FontDescriptor", fd);
  return fd;
}

std::string CffWidths::editDict(size_t off, size_t len, const std::function<std::string(int, const std::vector<double>&)>& edit) {
  std::string out;
  size_t p = off, e = off + len, start = off;
  while (p < e) {
    uint8_t b = data[p];
    if (b > 21) {
      if (b == 28) p += 3;
      else if (b == 29) p += 5;
      else if (b == 30) {
        ++p;
        while (p < e && (data[p] & 0xF) != 0xF && (data[p] >> 4) != 0xF) ++p;
        ++p;
      } else {
        p += b >= 247 && b <= 254 ? 2 : 1;
      }
      continue;
    }
    std::map<int, std::vector<double>> one;
    size_t next = p + (b == 12 ? 2 : 1);
    if (next > e) break;
    parseDict(start, next - start, one);
    std::string changed = one.empty() ? std::string() : edit(one.begin()->first, one.begin()->second);
    if (changed.empty()) out.append(reinterpret_cast<const char*>(data) + start, next - start);
    else out += changed + std::string(reinterpret_cast<const char*>(data) + p, next - p);
    p = start = next;
  }
  return out;
}

std::string CffWidths::withWidths(const std::map<uint32_t, double>& want) {
  using Spans = std::vector<std::pair<size_t, size_t>>;
  const char* raw = reinterpret_cast<const char*>(data);
  size_t size = data ? static_cast<size_t>(end - data) : 0;
  if (!ok || size < 4 || charstrings.size() > 0xFFFF) return std::string();
  Spans names, top, strings, globals;
  cur = data[2];
  if (!readIndex(names)) return std::string();
  size_t topStart = cur;
  if (!readIndex(top) || top.size() != 1) return std::string();
  size_t topEnd = cur;
  if (!readIndex(strings) || !readIndex(globals)) return std::string();
  std::map<int, std::vector<double>> topDict;
  parseDict(top[0].first, top[0].second, topDict);
  auto offset = [&](const std::map<int, std::vector<double>>& dict, int op) {
    auto it = dict.find(op);
    double v = it == dict.end() || it->second.empty() ? 0 : it->second.back();
    return v > 0 && v < static_cast<double>(size) ? static_cast<size_t>(v) : 0;
  };
  size_t csStart = offset(topDict, 17), fdArray = offset(topDict, 0x0c24);
  if (csStart < topEnd) return std::string();
  Spans glyphs, dicts;
  cur = csStart;
  if (!readIndex(glyphs)) return std::string();
  size_t csEnd = cur;
  if (fdArray) {
    cur = fdArray;
    if (!readIndex(dicts)) return std::string();
  } else {
    dicts = top;
  }
  bool cut = true;
  std::vector<Spans> locals;
  for (const auto& d : dicts) {
    std::map<int, std::vector<double>> dict, priv;
    parseDict(d.first, d.second, dict);
    locals.emplace_back();
    size_t at = offset(dict, 18);
    if (!at || dict[18].size() < 2 || dict[18][0] < 0 || dict[18][0] > static_cast<double>(size - at)) continue;
    parseDict(at, static_cast<size_t>(dict[18][0]), priv);
    double rel = priv.count(19) && !priv[19].empty() ? priv[19].back() : 0;
    if (rel <= 0 || rel + static_cast<double>(at) >= static_cast<double>(size)) continue;
    cur = at + static_cast<size_t>(rel);
    if ((at < csStart) != (cur < csStart)) cut = false;
    if (!readIndex(locals.back())) locals.back().clear();
  }
  auto operandLength = [](uint8_t b) { return b == 28 ? 3u : b == 255 ? 5u : b >= 247 ? 2u : 1u; };
  std::vector<std::string> chars;
  for (size_t g = 0; g < glyphs.size(); ++g) {
    std::string body(raw + glyphs[g].first, glyphs[g].second);
    auto it = want.find(static_cast<uint32_t>(g));
    size_t fd = fdSelectAll0 || g >= fdSel.size() || fdSel[g] >= fdPriv.size() ? 0 : fdSel[g];
    for (int depth = 0; it != want.end() && depth < 12; ++depth) {
      size_t i = 0, first = 0, last = 0, count = 0;
      while (i < body.size() && (static_cast<uint8_t>(body[i]) >= 32 || body[i] == 28)) {
        last = i;
        i += operandLength(static_cast<uint8_t>(body[i]));
        if (++count == 1) first = i;
      }
      if (i >= body.size()) return std::string();
      uint8_t op = static_cast<uint8_t>(body[i]);
      if (op == 10 || op == 29) {
        const Spans& subrs = op == 29 ? globals : locals[std::min(fd, locals.size() - 1)];
        uint8_t b = static_cast<uint8_t>(body[last]);
        auto at = [&](size_t k) { return static_cast<int>(static_cast<uint8_t>(body[last + k])); };
        long n = b == 28 ? static_cast<int16_t>((at(1) << 8) | at(2)) : b <= 246 ? b - 139 : b <= 250 ? (b - 247) * 256 + at(1) + 108 : b <= 254 ? -(b - 251) * 256 - at(1) - 108 : -100000;
        n += subrs.size() < 1240 ? 107 : subrs.size() < 33900 ? 1131 : 32768;
        if (!count || n < 0 || static_cast<size_t>(n) >= subrs.size()) return std::string();
        std::string inner(raw + subrs[static_cast<size_t>(n)].first, subrs[static_cast<size_t>(n)].second);
        if (!inner.empty() && inner.back() == 11) inner.pop_back();
        body = body.substr(0, last) + inner + body.substr(i + 1);
        continue;
      }
      bool has;
      if (op == 1 || op == 3 || op == 18 || op == 23 || op == 19 || op == 20) has = count % 2 == 1;
      else if (op == 21) has = count > 2;
      else if (op == 4 || op == 22) has = count > 1;
      else if (op == 14) has = count == 1 || count == 5;
      else return std::string();
      std::string number;
      GlyphPath path;
      path.out = &number;
      path.number(llround(it->second / fdScale[fd] - fdPriv[fd].second) * 65536);
      body = number + (has ? body.substr(first) : body);
      break;
    }
    chars.push_back(body);
  }
  std::string charIndex = cffIndex(chars);
  long long delta = 0, at = 0;
  auto moved = [&](double v) {
    long long o = static_cast<long long>(v);
    return cffInt(o + delta - (cut && o >= static_cast<long long>(csEnd) ? static_cast<long long>(csEnd - csStart) : 0));
  };
  auto privateAt = [&](const std::vector<double>& v) { return v.size() < 2 ? std::string() : cffInt(static_cast<long long>(v[0])) + moved(v[1]); };
  auto newTop = [&]() {
    return cffIndex({editDict(top[0].first, top[0].second, [&](int op, const std::vector<double>& v) {
      if (v.empty()) return std::string();
      if ((op == 15 && v[0] > 2) || (op == 16 && v[0] > 1) || op == 0x0c25) return moved(v[0]);
      if (op == 17) return cffInt(at);
      if (op == 0x0c24) return cffInt(at + static_cast<long long>(charIndex.size()));
      return op == 18 ? privateAt(v) : std::string();
    })});
  };
  std::string rest(raw + topEnd, csStart - topEnd);
  rest.append(raw + (cut ? csEnd : csStart), size - (cut ? csEnd : csStart));
  size_t topSize = newTop().size();
  delta = static_cast<long long>(topSize) - static_cast<long long>(topEnd - topStart);
  at = static_cast<long long>(topStart + topSize + rest.size());
  std::string out = std::string(raw, topStart) + newTop() + rest + charIndex;
  if (!fdArray) return out;
  std::vector<std::string> fds;
  for (const auto& d : dicts)
    fds.push_back(editDict(d.first, d.second, [&](int op, const std::vector<double>& v) { return op == 18 ? privateAt(v) : std::string(); }));
  return out + cffIndex(fds);
}

bool fitProgramWidths(Ctx& ctx, QPDFObjectHandle font, const FtFace& face, const std::map<uint32_t, double>& want) {
  QPDFObjectHandle old = fontFileStream(font.getKey("/FontDescriptor"));
  const std::string& data = face.data;
  if (!old.isStream() || data.size() < 12) return false;
  const char* key = font.getKey("/FontDescriptor").hasKey("/FontFile") ? "/FontFile" : font.getKey("/FontDescriptor").hasKey("/FontFile2") ? "/FontFile2" : "/FontFile3";
  std::string id = old.getObjGen().unparse();
  for (const auto& w : want) id += " " + std::to_string(w.first) + ":" + std::to_string(llround(w.second * 100));
  QPDFObjectHandle& made = ctx.fittedPrograms[id];
  if (!made.isInitialized()) {
    double upem = face.face->units_per_EM ? face.face->units_per_EM : 1000.0;
    std::string out;
    std::map<std::string, std::string> tables;
    if (std::string(key) == "/FontFile") {
      out = data;
    } else if (data.compare(0, 4, "OTTO") == 0 || be32(data, 0) == 0x00010000 || data.compare(0, 4, "true") == 0) {
      if (!readTables(data, tables) || tables["head"].size() < 54 || tables["maxp"].size() < 6 || tables["hhea"].size() < 36) return false;
      std::map<uint32_t, uint16_t> units;
      for (const auto& w : want) units[w.first] = static_cast<uint16_t>(std::clamp<long long>(llround(w.second * upem / 1000.0), 0, 65535));
      if (tables.count("CFF ")) {
        CffWidths cff(tables["CFF "]);
        std::string fitted = cff.withWidths(want);
        if (fitted.empty()) return false;
        tables["CFF "] = fitted;
      }
      if (tables.count("hmtx")) setAdvances(tables, be16(tables["maxp"], 4), units);
      put32(tables["head"], 8, 0);
      std::vector<std::string> order;
      for (const auto& t : tables)
        if (!t.second.empty()) order.push_back(t.first);
      out = writeSfnt(tables, order, be32(data, 0));
    } else {
      CffWidths cff(data);
      out = cff.withWidths(want);
    }
    if (out.empty()) return false;
    QPDFObjectHandle s = QPDFObjectHandle::newStream(&ctx.pdf, out);
    for (const char* k : {"/Subtype", "/Length1", "/Length2", "/Length3"})
      if (old.getDict().hasKey(k)) s.getDict().replaceKey(k, old.getDict().getKey(k));
    if (std::string(key) == "/FontFile2") s.getDict().replaceKey("/Length1", QPDFObjectHandle::newInteger(static_cast<long long>(out.size())));
    if (std::string(key) == "/FontFile") {
      std::map<std::string, long long> units;
      size_t matrix = data.find("/FontMatrix"), open = matrix == std::string::npos ? matrix : data.find_first_of("[{", matrix);
      double across = open == std::string::npos ? 0 : std::abs(std::strtod(data.c_str() + open + 1, nullptr)) * upem;
      if (across > 0) upem /= across;
      for (const auto& w : want) {
        char name[128] = "";
        if (!FT_Get_Glyph_Name(face.face, w.first, name, sizeof(name)) && *name) units[name] = llround(w.second * upem / 1000.0);
      }
      QPDFObjectHandle probe = QPDFObjectHandle::newDictionary(), fd = QPDFObjectHandle::newDictionary();
      fd.replaceKey("/FontFile", s);
      probe.replaceKey("/FontDescriptor", fd);
      if (!inlineType1MetricSubrs(probe, &units)) return false;
    }
    made = ctx.pdf.makeIndirectObject(s);
  }
  ownDescriptor(ctx, font).replaceKey(key, made);
  ctx.issue("FONT_PROGRAM_WIDTHS_FITTED", "set the widths inside the font program of " + nameOf(font.getKey("/BaseFont")) + " to the ones the document uses", true);
  return true;
}

bool simpleToCid(Ctx& ctx, FtLib& lib, QPDFObjectHandle font, QPDFObjectHandle& cmap) {
  QPDFObjectHandle fd = font.getKey("/FontDescriptor");
  FtFace face;
  if (!loadFace(lib, fontFileStream(fd), face)) return false;
  ensureSimpleToUnicode(ctx, lib, font);
  std::vector<FT_UInt> byCode = glyphsOfCodes(face, font);
  std::string map(512, '\0');
  for (int c = 0; c < 256; ++c) put16(map, static_cast<size_t>(c) * 2, static_cast<uint16_t>(byCode[c]));
  double missing = numOf(fd.getKey("/MissingWidth"), 0);
  int first = static_cast<int>(numOf(font.getKey("/FirstChar"), 0));
  QPDFObjectHandle widths = font.getKey("/Widths");
  QPDFObjectHandle row = QPDFObjectHandle::newArray();
  for (int c = 0; c < 256; ++c) {
    bool in = widths.isArray() && c >= first && c - first < widths.getArrayNItems() && widths.getArrayItem(c - first).isNumber();
    row.appendItem(in ? widths.getArrayItem(c - first) : QPDFObjectHandle::newReal(missing, 2));
  }
  QPDFObjectHandle cid = QPDFObjectHandle::newDictionary();
  cid.replaceKey("/Type", QPDFObjectHandle::newName("/Font"));
  cid.replaceKey("/Subtype", QPDFObjectHandle::newName("/CIDFontType2"));
  cid.replaceKey("/BaseFont", font.getKey("/BaseFont"));
  cid.replaceKey("/CIDSystemInfo", QPDFObjectHandle::parse("<< /Registry (Adobe) /Ordering (Identity) /Supplement 0 >>"));
  cid.replaceKey("/FontDescriptor", fd);
  cid.replaceKey("/W", QPDFObjectHandle::newArray({QPDFObjectHandle::newInteger(0), row}));
  cid.replaceKey("/CIDToGIDMap", ctx.pdf.makeIndirectObject(QPDFObjectHandle::newStream(&ctx.pdf, map)));
  if (!cmap.isStream()) cmap = oneByteCMap(ctx);
  for (const char* k : {"/FirstChar", "/LastChar", "/Widths", "/FontDescriptor"}) font.removeKey(k);
  font.replaceKey("/Subtype", QPDFObjectHandle::newName("/Type0"));
  font.replaceKey("/Encoding", cmap);
  font.replaceKey("/DescendantFonts", QPDFObjectHandle::newArray({ctx.pdf.makeIndirectObject(cid)}));
  return true;
}

bool simpleToCff(Ctx& ctx, FtLib& lib, QPDFObjectHandle font) {
  FtFace face;
  if (!loadFace(lib, fontFileStream(font.getKey("/FontDescriptor")), face)) return false;
  ensureSimpleToUnicode(ctx, lib, font);
  std::string program = outlinesToCff(face, nameOf(font.getKey("/BaseFont")).substr(1), glyphsOfCodes(face, font));
  if (program.empty()) return false;
  QPDFObjectHandle fd = ownDescriptor(ctx, font);
  QPDFObjectHandle s = QPDFObjectHandle::newStream(&ctx.pdf, program);
  s.getDict().replaceKey("/Subtype", QPDFObjectHandle::newName("/Type1C"));
  for (const char* k : {"/FontFile", "/FontFile2", "/CharSet", "/CIDSet"}) fd.removeKey(k);
  fd.replaceKey("/FontFile3", ctx.pdf.makeIndirectObject(s));
  long long flags = static_cast<long long>(numOf(fd.getKey("/Flags"), 0));
  fd.replaceKey("/Flags", QPDFObjectHandle::newInteger((flags & ~32LL) | 4));
  font.replaceKey("/Subtype", QPDFObjectHandle::newName("/Type1"));
  font.removeKey("/Encoding");
  return true;
}

std::string oneFaceOf(FtLib& lib, const std::string& data, const std::string& base) {
  if (data.size() < 16) return std::string();
  uint32_t count = be32(data, 8), pick = 0;
  for (uint32_t i = 0; i < count && i < 64; ++i) {
    FT_Face f = nullptr;
    if (FT_New_Memory_Face(lib.lib, reinterpret_cast<const FT_Byte*>(data.data()), static_cast<FT_Long>(data.size()), static_cast<FT_Long>(i), &f)) continue;
    const char* ps = FT_Get_Postscript_Name(f);
    bool same = ps && plainName(base) == ps;
    FT_Done_Face(f);
    if (!same) continue;
    pick = i;
    break;
  }
  if (12 + 4 * (static_cast<size_t>(pick) + 1) > data.size()) return std::string();
  size_t at = be32(data, 12 + 4 * static_cast<size_t>(pick));
  std::map<std::string, std::string> tables;
  if (!readTables(data, tables, at) || !tables.count("head") || tables["head"].size() < 12) return std::string();
  tables.erase("DSIG");
  put32(tables["head"], 8, 0);
  std::vector<std::string> order;
  for (const auto& t : tables) order.push_back(t.first);
  return writeSfnt(tables, order, be32(data, at));
}

bool settleProgramKind(Ctx& ctx, FtLib& lib, QPDFObjectHandle font, FontUse* use) {
  bool composite = nameIs(font.getKey("/Subtype"), "/Type0");
  QPDFObjectHandle holder = composite ? descendantOf(font) : font;
  if (!holder.isDictionary() || nameIs(holder.getKey("/Subtype"), "/Type3")) return true;
  QPDFObjectHandle fd = holder.getKey("/FontDescriptor"), program = fontFileStream(fd);
  if (!fd.isDictionary() || !program.isStream()) return true;
  std::string data;
  try {
    auto buf = program.getStreamData(qpdf_dl_all);
    data.assign(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
  } catch (...) {
    return true;
  }
  if (data.size() < 12) return true;
  std::string kind = nameOf(holder.getKey("/Subtype")), label = nameOf(program.getDict().getKey("/Subtype")), cff;
  std::string key = fd.getKey("/FontFile").isStream() ? "/FontFile" : fd.getKey("/FontFile2").isStream() ? "/FontFile2" : "/FontFile3";
  bool collection = data.compare(0, 4, "ttcf") == 0;
  bool open = data.compare(0, 4, "OTTO") == 0;
  bool outlines = be32(data, 0) == 0x00010000 || data.compare(0, 4, "true") == 0;
  bool compact = data[0] == 1 && data[1] == 0;
  bool type1 = data.compare(0, 2, "%!") == 0 || static_cast<unsigned char>(data[0]) == 0x80;
  if (outlines || open) {
    std::map<std::string, std::string> tables;
    if (!readTables(data, tables)) return true;
    open = tables.count("CFF ") && !tables.count("glyf");
    outlines = !open;
    if (open) cff = tables["CFF "];
  }
  bool loose = key == "/FontFile3" && label == "/OpenType";
  bool fits = false;
  if (outlines) fits = kind == (composite ? "/CIDFontType2" : "/TrueType") && (key == "/FontFile2" || loose);
  else if (open) fits = kind == (composite ? "/CIDFontType0" : "/Type1") && loose;
  else if (compact) fits = key == "/FontFile3" && (composite ? kind == "/CIDFontType0" && label == "/CIDFontType0C" : (kind == "/Type1" || kind == "/MMType1") && label == "/Type1C");
  else if (type1) fits = !composite && key == "/FontFile" && (kind == "/Type1" || kind == "/MMType1");
  else fits = !collection;
  if (ctx.opt.verifyOnly) return fits;
  if (fits) return !(compact && !composite && CffWidths(data).badReals && simpleToCff(ctx, lib, font));

  auto store = [&](const std::string& body, const char* where, const char* name, const char* sub) {
    QPDFObjectHandle own = ownDescriptor(ctx, holder);
    QPDFObjectHandle s = QPDFObjectHandle::newStream(&ctx.pdf, body);
    if (*name) s.getDict().replaceKey("/Subtype", QPDFObjectHandle::newName(name));
    else s.getDict().replaceKey("/Length1", QPDFObjectHandle::newInteger(static_cast<long long>(body.size())));
    for (const char* k : {"/FontFile", "/FontFile2", "/FontFile3"}) own.removeKey(k);
    own.replaceKey(where, ctx.pdf.makeIndirectObject(s));
    holder.replaceKey("/Subtype", QPDFObjectHandle::newName(sub));
  };
  if (composite) ownCidFont(ctx, font, holder);
  if (collection) {
    std::string one = oneFaceOf(lib, data, nameOf(font.getKey("/BaseFont")));
    if (one.empty()) return false;
    store(one, "/FontFile2", "", composite ? "/CIDFontType2" : "/TrueType");
    return be32(one, 0) == 0x4F54544F ? settleProgramKind(ctx, lib, font, use) : false;
  }
  if (composite) {
    if (outlines) {
      if (!holder.hasKey("/CIDToGIDMap")) holder.replaceKey("/CIDToGIDMap", QPDFObjectHandle::newName("/Identity"));
      store(data, "/FontFile2", "", "/CIDFontType2");
      return false;
    }
    bool byGlyph = kind == "/CIDFontType2";
    if (compact) cff = data;
    if (type1) {
      FtFace face;
      if (loadFace(lib, program, face)) cff = outlinesToCff(face, plainName(nameOf(font.getKey("/BaseFont"))), {}, true);
    }
    if (cff.empty()) return true;
    store(cff, "/FontFile3", "/CIDFontType0C", "/CIDFontType0");
    if (use && byGlyph) foldGlyphMap(ctx, lib, font, *use, true);
    if (nameIs(holder.getKey("/CIDToGIDMap"), "/Identity")) holder.removeKey("/CIDToGIDMap");
    return false;
  }
  if (compact) {
    FtFace face, again;
    std::vector<FT_UInt> before = loadFace(lib, program, face) ? glyphsOfCodes(face, font) : std::vector<FT_UInt>();
    QPDFObjectHandle past = font.shallowCopy();
    store(data, "/FontFile3", "/Type1C", kind == "/MMType1" ? "/MMType1" : "/Type1");
    if (before.empty() || !loadFace(lib, fontFileStream(font.getKey("/FontDescriptor")), again) || glyphsOfCodes(again, font) == before) return false;
    font.replaceKey("/Subtype", past.getKey("/Subtype"));
    font.replaceKey("/FontDescriptor", past.getKey("/FontDescriptor"));
  }
  return !simpleToCff(ctx, lib, font);
}

bool encodingToName(FtLib& lib, QPDFObjectHandle font, const FontUse* use) {
  QPDFObjectHandle enc = font.getKey("/Encoding");
  if (!enc.isDictionary() || !nameIs(font.getKey("/Subtype"), "/TrueType")) return false;
  std::string base = nameIs(enc.getKey("/BaseEncoding"), "/MacRomanEncoding") ? "/MacRomanEncoding" : "/WinAnsiEncoding";
  FtFace face;
  bool loaded = loadFace(lib, fontFileStream(font.getKey("/FontDescriptor")), face);
  std::vector<FT_UInt> before = loaded ? glyphsOfCodes(face, font) : std::vector<FT_UInt>();
  font.replaceKey("/Encoding", QPDFObjectHandle::newName(base));
  std::vector<FT_UInt> after = loaded ? glyphsOfCodes(face, font) : std::vector<FT_UInt>();
  bool same = loaded || !enc.hasKey("/Differences");
  for (int c = 0; loaded && c < 256; ++c)
    if (before[c] != after[c] && (!use || use->codes.count(static_cast<uint32_t>(c)))) same = false;
  if (!same) font.replaceKey("/Encoding", enc);
  return same;
}
}

void repairFonts(Ctx& ctx, const std::vector<std::string>& what, std::vector<std::string>& done, std::vector<std::string>& left) {
  std::set<std::string> want(what.begin(), what.end());
  auto on = [&](const char* k) { return want.count(k) != 0; };
  shareDirectFonts(ctx);
  std::vector<QPDFObjectHandle> fonts = documentFonts(ctx, false);
  std::map<QPDFObjGen, FontUse> uses = collectFontUse(ctx.pdf);
  std::set<QPDFObjGen> held;
  for (QPDFObjectHandle& f : documentFonts(ctx, true))
    if (f.isIndirect()) held.insert(f.getObjGen());
  FtLib lib;
  EmbedCache cache;
  auto useOf = [&](QPDFObjectHandle f) -> const FontUse* {
    auto it = f.isIndirect() ? uses.find(f.getObjGen()) : uses.end();
    return it == uses.end() ? nullptr : &it->second;
  };
  auto type = [](QPDFObjectHandle f) { return nameOf(f.getKey("/Subtype")); };
  auto label = [](QPDFObjectHandle f) { return plainName(nameOf(f.getKey("/BaseFont"))); };
  auto step = [&](const std::string& text, const std::function<bool(QPDFObjectHandle)>& fn) {
    std::set<std::string> names;
    int n = 0;
    for (QPDFObjectHandle& f : fonts) {
      size_t before = ctx.res.issues.size();
      bool hit = false;
      try {
        hit = fn(f);
      } catch (const std::exception& e) {
        left.push_back(label(f) + ": " + e.what());
      }
      if (!hit && ctx.res.issues.size() == before) continue;
      ++n;
      names.insert(label(f));
    }
    if (!n) return;
    std::string list;
    for (const std::string& s : names) list += (list.empty() ? "" : ", ") + s;
    done.push_back(text + " (" + list + ")");
  };

  if (on("embed") || on("embed_all")) {
    step("embedded missing fonts", [&](QPDFObjectHandle f) {
      if (type(f) == "/Type3" || fontEmbedded(f)) return false;
      const FontUse* u = useOf(f);
      if (!on("embed_all") && (!u || !u->visibleShow)) return false;
      bool ok = type(f) == "/Type0"
                    ? embedCjkSubstitute(ctx, lib, cache, f, u) || embedCidSubstitute(ctx, lib, cache, f, u) || embedWorldSubstitute(ctx, f)
                    : (simpleCoveredByLiberation(lib, cache, f) && embedSimpleSubstitute(ctx, lib, cache, f)) || embedWorldSubstitute(ctx, f);
      if (!ok) left.push_back("no font could be found for " + label(f));
      return ok;
    });
  }
  if (on("names")) step("corrected font names", [&](QPDFObjectHandle f) { if (fontEmbedded(f)) sanitizeFontNames(ctx, f); return false; });
  if (on("lengths")) step("corrected font program lengths", [&](QPDFObjectHandle f) { return fontEmbedded(f) && fixProgramLengths(f, true); });
  if (on("cmap")) {
    step("repaired character maps", [&](QPDFObjectHandle f) {
      if (type(f) != "/Type0") return false;
      if (!predefinedCMap(f.getKey("/Encoding"))) embedFallbackCMap(ctx, f);
      fixEmbeddedCMap(ctx, f);
      return false;
    });
  }
  if (on("system_info")) {
    step("matched character collections", [&](QPDFObjectHandle f) { if (type(f) == "/Type0") syncRosWithPredefined(ctx, f); return false; });
  }
  if (on("cid_to_gid")) {
    step("added glyph maps", [&](QPDFObjectHandle f) { if (type(f) == "/Type0" && fontEmbedded(f)) ensureCidToGidMap(ctx, f); return false; });
  }
  if (on("symbolic_cmaps")) {
    step("made symbolic fonts readable", [&](QPDFObjectHandle f) {
      if (type(f) != "/TrueType" || symbolicCmapAction(lib, f, false) != 1) return false;
      FtFace face;
      if (!loadFace(lib, fontFileStream(f.getKey("/FontDescriptor")), face)) return false;
      std::vector<FT_UInt> before = glyphsOfCodes(face, f);
      QPDFObjectHandle oldEnc = f.getKey("/Encoding"), oldFd = f.getKey("/FontDescriptor");
      QPDFObjectHandle fd = ownDescriptor(ctx, f);
      long long flags = fd.getKey("/Flags").getIntValue();
      fd.replaceKey("/Flags", QPDFObjectHandle::newInteger((flags & ~4LL) | 32));
      f.replaceKey("/Encoding", QPDFObjectHandle::newName("/WinAnsiEncoding"));
      std::vector<FT_UInt> after = glyphsOfCodes(face, f);
      const FontUse* u = useOf(f);
      for (int c = 0; c < 256; ++c) {
        if (before[c] == after[c] || !u || !u->codes.count(static_cast<uint32_t>(c))) continue;
        f.replaceKey("/FontDescriptor", oldFd);
        if (oldEnc.isNull()) f.removeKey("/Encoding");
        else f.replaceKey("/Encoding", oldEnc);
        left.push_back(label(f) + " would show other characters without its symbolic mark");
        return false;
      }
      return true;
    });
  }
  if (on("encoding")) {
    step("corrected font encodings", [&](QPDFObjectHandle f) {
      if (type(f) != "/TrueType" || !fontEmbedded(f)) return false;
      fixNonsymbolicTtfEncoding(ctx, f);
      if (!isSymbolic(f.getKey("/FontDescriptor")) || !f.hasKey("/Encoding")) return false;
      f.removeKey("/Encoding");
      return true;
    });
  }
  if (on("encoding_name")) {
    step("wrote font encodings as names", [&](QPDFObjectHandle f) {
      if (!f.getKey("/Encoding").isDictionary() || type(f) != "/TrueType") return false;
      if (encodingToName(lib, f, useOf(f))) return true;
      left.push_back(label(f) + " needs its own encoding to show the right characters");
      return false;
    });
  }
  if (on("widths")) {
    step("corrected character widths", [&](QPDFObjectHandle f) {
      if (type(f) == "/Type3") syncType3Widths(ctx, f, nullptr);
      else if (!fontEmbedded(f)) return false;
      else if (type(f) == "/Type0") syncCidFontWidths(ctx, lib, f, nullptr, true);
      else syncSimpleFontWidths(ctx, lib, f, nullptr, true);
      return false;
    });
  }
  if (on("to_unicode")) {
    step("added text meaning to fonts", [&](QPDFObjectHandle f) {
      if (type(f) == "/Type0") ensureCidToUnicode(ctx, lib, f, true);
      else ensureSimpleToUnicode(ctx, lib, f, true);
      return false;
    });
  }
  bool toCid = on("to_cid") || on("to_cid_differences"), toCff = on("to_cff") || on("to_cff_differences");
  if (toCid || toCff) {
    bool onlyDifferences = !on("to_cid") && !on("to_cff");
    QPDFObjectHandle cmap = QPDFObjectHandle::newNull();
    step(toCff ? "converted TrueType fonts to CFF" : "converted TrueType fonts to composite fonts", [&](QPDFObjectHandle f) {
      if (type(f) != "/TrueType" || !fontEmbedded(f) || (f.isIndirect() && held.count(f.getObjGen()))) return false;
      QPDFObjectHandle enc = f.getKey("/Encoding");
      if (onlyDifferences && !(enc.isDictionary() && enc.getKey("/Differences").isArray())) return false;
      bool ok = toCff ? simpleToCff(ctx, lib, f) : simpleToCid(ctx, lib, f, cmap);
      if (!ok) left.push_back(label(f) + " could not be converted");
      return ok;
    });
  }
  if (on("subset")) {
    struct Group {
      std::vector<QPDFObjectHandle> fonts;
      std::set<uint32_t> keep;
      bool whole = false;
    };
    std::map<QPDFObjGen, Group> groups;
    std::set<QPDFObjGen> heldPrograms;
    for (QPDFObjectHandle& f : documentFonts(ctx, true)) {
      QPDFObjectHandle p = fontFileStream(descriptorOf(f));
      if (p.isStream()) heldPrograms.insert(p.getObjGen());
    }
    for (QPDFObjectHandle& f : fonts) {
      if (type(f) == "/Type3" || !fontEmbedded(f)) continue;
      QPDFObjectHandle program = fontFileStream(descriptorOf(f));
      if (!program.isStream()) continue;
      Group& g = groups[program.getObjGen()];
      g.fonts.push_back(f);
      const FontUse* u = useOf(f);
      FtFace face;
      if (heldPrograms.count(program.getObjGen()) || (u && u->inPattern) || !loadFace(lib, program, face) ||
          (u && !usedGlyphs(lib, face, f, *u, g.keep))) {
        g.whole = true;
      }
    }
    int n = 0;
    for (auto& kv : groups) {
      Group& g = kv.second;
      if (g.whole) continue;
      QPDFObjectHandle fd = descriptorOf(g.fonts[0]);
      QPDFObjectHandle program = fontFileStream(fd);
      FtFace face;
      if (!loadFace(lib, program, face)) continue;
      if (fd.hasKey("/FontFile")) {
        left.push_back(label(g.fonts[0]) + " is a Type 1 program and stays whole");
        continue;
      }
      std::string small = fd.hasKey("/FontFile2") ? subsetTrueType(face.data, g.keep, nullptr, true) : subsetOutlines(face.data, g.keep, face.face);
      if (small.empty() || small.size() * 20 > face.data.size() * 19) continue;
      FtFace check;
      check.data = small;
      if (FT_New_Memory_Face(lib.lib, reinterpret_cast<const FT_Byte*>(check.data.data()), static_cast<FT_Long>(check.data.size()), 0, &check.face) != 0) {
        check.face = nullptr;
        left.push_back(label(g.fonts[0]) + " could not be reduced");
        continue;
      }
      program.replaceStreamData(small, QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull());
      if (fd.hasKey("/FontFile2")) program.getDict().replaceKey("/Length1", QPDFObjectHandle::newInteger(static_cast<long long>(small.size())));
      std::string name = subsetTag(g.keep, std::to_string(kv.first.getObj())) + "+" + label(g.fonts[0]);
      for (QPDFObjectHandle& f : g.fonts) {
        QPDFObjectHandle own = descriptorOf(f);
        bool hadCidSet = own.hasKey("/CIDSet"), hadCharSet = own.hasKey("/CharSet");
        own.removeKey("/CIDSet");
        own.removeKey("/CharSet");
        renameFont(f, name);
        if (hadCidSet) ensureCidSet(ctx, lib, f);
        if (hadCharSet) ensureCharSet(ctx, lib, f);
      }
      ++n;
    }
    if (n) done.push_back("kept only the used characters of " + std::to_string(n) + (n == 1 ? " font" : " fonts"));
  }
  if (on("cid_set")) step("listed the characters of composite fonts", [&](QPDFObjectHandle f) { if (type(f) == "/Type0") ensureCidSet(ctx, lib, f); return false; });
  if (on("char_set")) {
    step("listed the characters of Type 1 fonts", [&](QPDFObjectHandle f) {
      if (type(f) == "/Type1" || type(f) == "/MMType1") ensureCharSet(ctx, lib, f);
      return false;
    });
  }
  if (on("unique") || on("unique_clashes")) {
    std::map<std::string, std::set<QPDFObjGen>> programs;
    for (QPDFObjectHandle& f : fonts) {
      QPDFObjectHandle p = fontFileStream(descriptorOf(f));
      if (p.isStream()) programs[nameOf(f.getKey("/BaseFont"))].insert(p.getObjGen());
    }
    std::map<QPDFObjGen, std::string> named;
    std::set<std::string> taken;
    int serial = 0;
    step("gave fonts their own names", [&](QPDFObjectHandle f) {
      QPDFObjectHandle p = fontFileStream(descriptorOf(f));
      std::string base = nameOf(f.getKey("/BaseFont"));
      if (!p.isStream() || (f.isIndirect() && held.count(f.getObjGen()))) return false;
      if (!on("unique") && programs[base].size() < 2) return false;
      std::string& name = named[p.getObjGen()];
      if (name.empty()) {
        do {
          ++serial;
          name = isSubsetName(base) ? subsetTag({static_cast<uint32_t>(serial)}, base) + "+" + base.substr(8)
                                    : "F" + std::to_string(serial) + "_" + base.substr(1);
        } while (!taken.insert(name).second);
      }
      renameFont(f, name);
      return true;
    });
  }
}
}
