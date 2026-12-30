#include "fixup.hh"

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFWriter.hh>

#include <openjpeg.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

#include "images.hh"
#include "limits.hh"
#include "passes.hh"
#include "profile_events.hh"
#include "util.hh"

namespace pdfa {
void gatherDocumentFacts(Ctx& ctx, Events& ev);
void gatherPageFacts(Ctx& ctx, Events& ev);

namespace {
using Obj = QPDFObjectHandle;

struct Run {
  int len;
  int bits;
  unsigned code;
};

const Run kWhite[] = {
    {0, 8, 0x35},     {1, 6, 0x07},     {2, 4, 0x07},     {3, 4, 0x08},     {4, 4, 0x0B},     {5, 4, 0x0C},     {6, 4, 0x0E},
    {7, 4, 0x0F},     {8, 5, 0x13},     {9, 5, 0x14},     {10, 5, 0x07},    {11, 5, 0x08},    {12, 6, 0x08},    {13, 6, 0x03},
    {14, 6, 0x34},    {15, 6, 0x35},    {16, 6, 0x2A},    {17, 6, 0x2B},    {18, 7, 0x27},    {19, 7, 0x0C},    {20, 7, 0x08},
    {21, 7, 0x17},    {22, 7, 0x03},    {23, 7, 0x04},    {24, 7, 0x28},    {25, 7, 0x2B},    {26, 7, 0x13},    {27, 7, 0x24},
    {28, 7, 0x18},    {29, 8, 0x02},    {30, 8, 0x03},    {31, 8, 0x1A},    {32, 8, 0x1B},    {33, 8, 0x12},    {34, 8, 0x13},
    {35, 8, 0x14},    {36, 8, 0x15},    {37, 8, 0x16},    {38, 8, 0x17},    {39, 8, 0x28},    {40, 8, 0x29},    {41, 8, 0x2A},
    {42, 8, 0x2B},    {43, 8, 0x2C},    {44, 8, 0x2D},    {45, 8, 0x04},    {46, 8, 0x05},    {47, 8, 0x0A},    {48, 8, 0x0B},
    {49, 8, 0x52},    {50, 8, 0x53},    {51, 8, 0x54},    {52, 8, 0x55},    {53, 8, 0x24},    {54, 8, 0x25},    {55, 8, 0x58},
    {56, 8, 0x59},    {57, 8, 0x5A},    {58, 8, 0x5B},    {59, 8, 0x4A},    {60, 8, 0x4B},    {61, 8, 0x32},    {62, 8, 0x33},
    {63, 8, 0x34},    {64, 5, 0x1B},    {128, 5, 0x12},   {192, 6, 0x17},   {256, 7, 0x37},   {320, 8, 0x36},   {384, 8, 0x37},
    {448, 8, 0x64},   {512, 8, 0x65},   {576, 8, 0x68},   {640, 8, 0x67},   {704, 9, 0xCC},   {768, 9, 0xCD},   {832, 9, 0xD2},
    {896, 9, 0xD3},   {960, 9, 0xD4},   {1024, 9, 0xD5},  {1088, 9, 0xD6},  {1152, 9, 0xD7},  {1216, 9, 0xD8},  {1280, 9, 0xD9},
    {1344, 9, 0xDA},  {1408, 9, 0xDB},  {1472, 9, 0x98},  {1536, 9, 0x99},  {1600, 9, 0x9A},  {1664, 6, 0x18},  {1728, 9, 0x9B},
    {1792, 11, 0x08}, {1856, 11, 0x0C}, {1920, 11, 0x0D}, {1984, 12, 0x12}, {2048, 12, 0x13}, {2112, 12, 0x14}, {2176, 12, 0x15},
    {2240, 12, 0x16}, {2304, 12, 0x17}, {2368, 12, 0x1C}, {2432, 12, 0x1D}, {2496, 12, 0x1E}, {2560, 12, 0x1F}};

const Run kBlack[] = {
    {0, 10, 0x37},    {1, 3, 0x02},     {2, 2, 0x03},     {3, 2, 0x02},     {4, 3, 0x03},     {5, 4, 0x03},     {6, 4, 0x02},
    {7, 5, 0x03},     {8, 6, 0x05},     {9, 6, 0x04},     {10, 7, 0x04},    {11, 7, 0x05},    {12, 7, 0x07},    {13, 8, 0x04},
    {14, 8, 0x07},    {15, 9, 0x18},    {16, 10, 0x17},   {17, 10, 0x18},   {18, 10, 0x08},   {19, 11, 0x67},   {20, 11, 0x68},
    {21, 11, 0x6C},   {22, 11, 0x37},   {23, 11, 0x28},   {24, 11, 0x17},   {25, 11, 0x18},   {26, 12, 0xCA},   {27, 12, 0xCB},
    {28, 12, 0xCC},   {29, 12, 0xCD},   {30, 12, 0x68},   {31, 12, 0x69},   {32, 12, 0x6A},   {33, 12, 0x6B},   {34, 12, 0xD2},
    {35, 12, 0xD3},   {36, 12, 0xD4},   {37, 12, 0xD5},   {38, 12, 0xD6},   {39, 12, 0xD7},   {40, 12, 0x6C},   {41, 12, 0x6D},
    {42, 12, 0xDA},   {43, 12, 0xDB},   {44, 12, 0x54},   {45, 12, 0x55},   {46, 12, 0x56},   {47, 12, 0x57},   {48, 12, 0x64},
    {49, 12, 0x65},   {50, 12, 0x52},   {51, 12, 0x53},   {52, 12, 0x24},   {53, 12, 0x37},   {54, 12, 0x38},   {55, 12, 0x27},
    {56, 12, 0x28},   {57, 12, 0x58},   {58, 12, 0x59},   {59, 12, 0x2B},   {60, 12, 0x2C},   {61, 12, 0x5A},   {62, 12, 0x66},
    {63, 12, 0x67},   {64, 10, 0x0F},   {128, 12, 0xC8},  {192, 12, 0xC9},  {256, 12, 0x5B},  {320, 12, 0x33},  {384, 12, 0x34},
    {448, 12, 0x35},  {512, 13, 0x6C},  {576, 13, 0x6D},  {640, 13, 0x4A},  {704, 13, 0x4B},  {768, 13, 0x4C},  {832, 13, 0x4D},
    {896, 13, 0x72},  {960, 13, 0x73},  {1024, 13, 0x74}, {1088, 13, 0x75}, {1152, 13, 0x76}, {1216, 13, 0x77}, {1280, 13, 0x52},
    {1344, 13, 0x53}, {1408, 13, 0x54}, {1472, 13, 0x55}, {1536, 13, 0x5A}, {1600, 13, 0x5B}, {1664, 13, 0x64}, {1728, 13, 0x65},
    {1792, 11, 0x08}, {1856, 11, 0x0C}, {1920, 11, 0x0D}, {1984, 12, 0x12}, {2048, 12, 0x13}, {2112, 12, 0x14}, {2176, 12, 0x15},
    {2240, 12, 0x16}, {2304, 12, 0x17}, {2368, 12, 0x1C}, {2432, 12, 0x1D}, {2496, 12, 0x1E}, {2560, 12, 0x1F}};

struct FaxWriter {
  std::string out;
  unsigned hold = 0;
  int held = 0;

  void put(unsigned code, int bits) {
    for (int i = bits - 1; i >= 0; --i) {
      hold = (hold << 1) | ((code >> i) & 1);
      if (++held == 8) {
        out += static_cast<char>(hold);
        hold = 0;
        held = 0;
      }
    }
  }

  void run(int len, bool black) {
    const Run* table = black ? kBlack : kWhite;
    while (len >= 2624) {
      put(0x1F, 12);
      len -= 2560;
    }
    if (len >= 64) {
      const Run& r = table[63 + len / 64];
      put(r.code, r.bits);
      len %= 64;
    }
    put(table[len].code, table[len].bits);
  }
};

std::string encodeFax(const std::string& bits, int width, int height) {
  size_t rowBytes = (static_cast<size_t>(width) + 7) / 8;
  std::string blank(rowBytes, '\xff');
  auto black = [&](const char* row, int x) { return ((static_cast<unsigned char>(row[x / 8]) >> (7 - x % 8)) & 1) == 0; };
  auto next = [&](const char* row, int x, bool color) {
    while (x < width && black(row, x) == color) ++x;
    return x;
  };
  FaxWriter w;
  const char* above = blank.data();
  for (int y = 0; y < height; ++y) {
    const char* row = bits.data() + y * rowBytes;
    int a0 = -1;
    bool color = false;
    while (a0 < width) {
      int from = std::max(a0, 0);
      int a1 = a0 < 0 && black(row, 0) ? 0 : next(row, from, color);
      int b1 = a0 + 1;
      if (a0 < 0) {
        b1 = black(above, 0) ? 0 : next(above, 0, false);
      } else {
        while (b1 < width && !(black(above, b1) != color && black(above, b1 - 1) == color)) ++b1;
      }
      int b2 = b1 < width ? next(above, b1, !color) : width;
      if (b2 < a1) {
        w.put(1, 4);
        a0 = b2;
        continue;
      }
      int d = a1 - b1;
      if (d >= -3 && d <= 3) {
        static const Run vertical[] = {{0, 7, 0x02}, {0, 6, 0x02}, {0, 3, 0x02}, {0, 1, 0x01}, {0, 3, 0x03}, {0, 6, 0x03}, {0, 7, 0x03}};
        w.put(vertical[d + 3].code, vertical[d + 3].bits);
        a0 = a1;
        color = !color;
      } else {
        int a2 = a1 < width ? next(row, a1, !color) : width;
        w.put(1, 3);
        w.run(a1 - from, color);
        w.run(a2 - a1, !color);
        a0 = a2;
      }
      if (a0 >= width) break;
    }
    above = row;
  }
  w.put(1, 12);
  w.put(1, 12);
  while (w.held) w.put(0, 1);
  return w.out;
}

std::string encodeJpx(const std::string& px, int w, int h, int comps, int quality) {
  std::vector<opj_image_cmptparm_t> parts(static_cast<size_t>(comps));
  for (opj_image_cmptparm_t& p : parts) {
    std::memset(&p, 0, sizeof(p));
    p.dx = p.dy = 1;
    p.w = static_cast<OPJ_UINT32>(w);
    p.h = static_cast<OPJ_UINT32>(h);
    p.prec = 8;
  }
  opj_image_t* img = opj_image_create(static_cast<OPJ_UINT32>(comps), parts.data(),
                                      comps == 1 ? OPJ_CLRSPC_GRAY : comps == 4 ? OPJ_CLRSPC_CMYK : OPJ_CLRSPC_SRGB);
  if (!img) return std::string();
  img->x1 = static_cast<OPJ_UINT32>(w);
  img->y1 = static_cast<OPJ_UINT32>(h);
  for (size_t i = 0, n = static_cast<size_t>(w) * h; i < n; ++i)
    for (int c = 0; c < comps; ++c) img->comps[c].data[i] = static_cast<unsigned char>(px[i * comps + c]);
  opj_cparameters_t prm;
  opj_set_default_encoder_parameters(&prm);
  prm.tcp_numlayers = 1;
  prm.tcp_mct = comps == 3 ? 1 : 0;
  for (prm.numresolution = 6; prm.numresolution > 1 && (std::min(w, h) >> (prm.numresolution - 1)) < 1;) --prm.numresolution;
  if (quality >= 100) {
    prm.cp_disto_alloc = 1;
    prm.tcp_rates[0] = 0;
  } else {
    prm.irreversible = 1;
    prm.cp_fixed_quality = 1;
    prm.tcp_distoratio[0] = static_cast<float>(28.0 + quality * 0.18);
  }
  std::pair<std::string, size_t> sink;
  std::string out;
  opj_codec_t* codec = opj_create_compress(OPJ_CODEC_JP2);
  opj_stream_t* stream = opj_stream_create(1 << 16, OPJ_FALSE);
  if (codec && stream && opj_setup_encoder(codec, &prm, img)) {
    opj_stream_set_user_data(stream, &sink, nullptr);
    opj_stream_set_write_function(stream, [](void* data, OPJ_SIZE_T n, void* user) -> OPJ_SIZE_T {
      auto& s = *static_cast<std::pair<std::string, size_t>*>(user);
      if (s.first.size() < s.second + n) s.first.resize(s.second + n);
      std::memcpy(&s.first[s.second], data, n);
      s.second += n;
      return n;
    });
    opj_stream_set_skip_function(stream, [](OPJ_OFF_T n, void* user) -> OPJ_OFF_T {
      auto& s = *static_cast<std::pair<std::string, size_t>*>(user);
      s.second += static_cast<size_t>(n);
      if (s.first.size() < s.second) s.first.resize(s.second);
      return n;
    });
    opj_stream_set_seek_function(stream, [](OPJ_OFF_T n, void* user) -> OPJ_BOOL {
      static_cast<std::pair<std::string, size_t>*>(user)->second = static_cast<size_t>(n);
      return OPJ_TRUE;
    });
    if (opj_start_compress(codec, img, stream) && opj_encode(codec, stream) && opj_end_compress(codec, stream)) out = sink.first;
  }
  if (stream) opj_stream_destroy(stream);
  if (codec) opj_destroy_codec(codec);
  opj_image_destroy(img);
  return out;
}

int intOf(Obj d, const char* key, int none = 0) { return d.getKey(key).isInteger() ? static_cast<int>(d.getKey(key).getIntValue()) : none; }
bool isStencil(Obj d) { return d.getKey("/ImageMask").isBool() && d.getKey("/ImageMask").getBoolValue(); }
bool familyIs(Obj cs, const char* a, const char* b = "") {
  std::string n = cs.isArray() && cs.getArrayNItems() ? nameOf(cs.getArrayItem(0)) : nameOf(cs);
  return n == a || n == b;
}
bool isIndexed(Obj d) { return familyIs(d.getKey("/ColorSpace"), "/Indexed", "/I"); }
bool isBitmap(Obj d) {
  std::string f = lastFilter(d);
  return isStencil(d) || f == "/JBIG2Decode" || f == "/CCITTFaxDecode" || f == "/CCF" || (f != "/JPXDecode" && intOf(d, "/BitsPerComponent", 8) == 1 && familyIs(d.getKey("/ColorSpace"), "/DeviceGray", "/CalGray")) ||
         (f != "/JPXDecode" && intOf(d, "/BitsPerComponent", 8) == 1 && !isIndexed(d));
}

int channelsOf(Obj image) {
  Obj d = image.getDict(), cs = d.getKey("/ColorSpace");
  if (isIndexed(d)) cs = cs.getArrayItem(1);
  if (cs.isNull() && lastFilter(d) == "/JPXDecode") {
    try {
      auto buf = image.getStreamData(qpdf_dl_generalized);
      return jpxChannels(std::string(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize())) < 3 ? 1 : 3;
    } catch (...) {
      return 3;
    }
  }
  bool gray = familyIs(cs, "/DeviceGray", "/CalGray") || familyIs(cs, "/Separation") ||
              (familyIs(cs, "/ICCBased") && cs.getArrayItem(1).isStream() && numOf(cs.getArrayItem(1).getDict().getKey("/N"), 3) == 1);
  return gray ? 1 : 3;
}

std::string kindOf(Obj d, int comps) { return isBitmap(d) ? "bitmap" : comps == 1 ? "grey" : "colour"; }

bool kindWanted(const std::string& wanted, const std::string& kind) {
  return wanted.empty() || wanted == "all" || wanted == kind || (wanted == "colour_and_grey" && kind != "bitmap");
}

bool readBits(Ctx& ctx, Obj image, std::string& bits) {
  Obj d = image.getDict();
  int w = intOf(d, "/Width"), h = intOf(d, "/Height");
  if (w <= 0 || h <= 0 || static_cast<long long>(w) * h > kMaxImagePixels) return false;
  size_t need = ((static_cast<size_t>(w) + 7) / 8) * h;
  std::string f = lastFilter(d);
  if (f != "/JBIG2Decode" && f != "/CCITTFaxDecode" && f != "/CCF") {
    try {
      auto buf = image.getStreamData(qpdf_dl_all);
      bits.assign(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
    } catch (...) {
      return false;
    }
    if (bits.size() < need) return false;
    bits.resize(need);
    return true;
  }
  if (!ctx.opt.renderPdf) return false;
  std::string pdf;
  try {
    QPDF tiny;
    tiny.emptyPDF();
    Obj copy = tiny.copyForeignObject(image);
    for (const char* k : {"/ImageMask", "/Decode", "/Mask", "/SMask", "/OC", "/Metadata", "/Interpolate"}) copy.getDict().removeKey(k);
    copy.getDict().replaceKey("/ColorSpace", Obj::newName("/DeviceGray"));
    copy.getDict().replaceKey("/BitsPerComponent", Obj::newInteger(1));
    Obj page = Obj::parse("<< /Type /Page /MediaBox [0 0 " + std::to_string(w) + " " + std::to_string(h) + "] /Resources << /XObject << >> >> >>");
    page.getKey("/Resources").getKey("/XObject").replaceKey("/Im0", copy);
    page.replaceKey("/Contents", tiny.newStream(std::to_string(w) + " 0 0 " + std::to_string(h) + " 0 0 cm /Im0 Do"));
    QPDFPageDocumentHelper(tiny).addPage(QPDFPageObjectHelper(tiny.makeIndirectObject(page)), false);
    QPDFWriter writer(tiny);
    writer.setOutputMemory();
    writer.write();
    auto buf = writer.getBufferSharedPointer();
    pdf.assign(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
  } catch (...) {
    return false;
  }
  int rw = 0, rh = 0;
  std::string rgb;
  if (!ctx.opt.renderPdf(pdf, 72.0, rw, rh, rgb) || rw != w || rh != h || rgb.size() < static_cast<size_t>(w) * h * 3) return false;
  bits.assign(need, '\0');
  size_t rowBytes = (static_cast<size_t>(w) + 7) / 8;
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x)
      if (static_cast<unsigned char>(rgb[(static_cast<size_t>(y) * w + x) * 3 + 1]) >= 128) bits[y * rowBytes + x / 8] |= static_cast<char>(0x80 >> (x % 8));
  return true;
}

void writeBits(Obj image, const std::string& bits, int w, int h, const std::string& codec) {
  Obj d = image.getDict();
  if (codec == "zip") {
    image.replaceStreamData(flateCompress(bits, 9), Obj::newName("/FlateDecode"), Obj::newNull());
    d.removeKey("/DecodeParms");
  } else {
    Obj parms = Obj::newDictionary();
    parms.replaceKey("/K", Obj::newInteger(-1));
    parms.replaceKey("/Columns", Obj::newInteger(w));
    parms.replaceKey("/Rows", Obj::newInteger(h));
    image.replaceStreamData(encodeFax(bits, w, h), Obj::newName("/CCITTFaxDecode"), parms);
  }
  d.replaceKey("/Width", Obj::newInteger(w));
  d.replaceKey("/Height", Obj::newInteger(h));
  if (!isStencil(d)) d.replaceKey("/BitsPerComponent", Obj::newInteger(1));
}

struct Pixels {
  RawImage img;
  bool ok = false;
};

bool readPixels(Obj image, RawImage& img) {
  Obj d = image.getDict();
  if (intOf(d, "/SMaskInData") != 0) return false;
  bool decode = d.getKey("/Decode").isArray();
  if (decode && (familyIs(d.getKey("/ColorSpace"), "/Lab") || isIndexed(d))) return false;
  img = decodeImage(image);
  return img.ok && img.width == intOf(d, "/Width") && img.height == intOf(d, "/Height") &&
         img.samples.size() >= static_cast<size_t>(img.width) * img.height * img.comps;
}

bool writePixels(Obj image, const std::string& px, int w, int h, int comps, const std::string& codec, int quality) {
  Obj d = image.getDict();
  std::string data, filter;
  bool parms = false;
  if (codec == "jpeg" && (comps == 1 || comps == 3 || comps == 4)) {
    data = comps == 4 ? encodeCmykJpeg(px, w, h, quality) : encodeJpeg(px, w, h, comps, quality);
    filter = "/DCTDecode";
  } else if (codec == "jpeg2000" && (comps == 1 || comps == 3 || comps == 4)) {
    data = encodeJpx(px, w, h, comps, quality);
    filter = "/JPXDecode";
  }
  if (data.empty()) {
    data = flateCompress(predicted(px, static_cast<size_t>(w) * comps, comps), 9);
    filter = "/FlateDecode";
    parms = true;
  }
  if (data.empty()) return false;
  Obj cs = d.getKey("/ColorSpace");
  if (cs.isNull()) d.replaceKey("/ColorSpace", Obj::newName(comps == 4 ? "/DeviceCMYK" : comps == 3 ? "/DeviceRGB" : "/DeviceGray"));
  else if (isIndexed(d)) d.replaceKey("/ColorSpace", cs.getArrayItem(1));
  Obj p = Obj::newNull();
  if (parms) {
    p = Obj::newDictionary();
    p.replaceKey("/Predictor", Obj::newInteger(15));
    p.replaceKey("/Colors", Obj::newInteger(comps));
    p.replaceKey("/BitsPerComponent", Obj::newInteger(8));
    p.replaceKey("/Columns", Obj::newInteger(w));
  }
  image.replaceStreamData(data, Obj::newName(filter), p);
  image.setFilterOnWrite(!parms);
  if (!parms) d.removeKey("/DecodeParms");
  d.replaceKey("/Width", Obj::newInteger(w));
  d.replaceKey("/Height", Obj::newInteger(h));
  d.replaceKey("/BitsPerComponent", Obj::newInteger(8));
  for (const char* k : {"/Decode", "/SMaskInData"}) d.removeKey(k);
  return true;
}

std::string codecOf(Obj d) {
  std::string f = lastFilter(d);
  return f == "/DCTDecode" || f == "/DCT" ? "jpeg" : f == "/JPXDecode" ? "jpeg2000" : f == "/CCITTFaxDecode" || f == "/CCF" || f == "/JBIG2Decode" ? "ccitt_g4" : "zip";
}

double kernel(const std::string& method, double x) {
  x = std::fabs(x);
  if (method == "average") return x <= 0.5 ? 1 : 0;
  if (method == "lanczos") {
    if (x < 1e-9) return 1;
    if (x >= 3) return 0;
    double t = M_PI * x;
    return 3 * std::sin(t) * std::sin(t / 3) / (t * t);
  }
  if (x < 1) return 1.5 * x * x * x - 2.5 * x * x + 1;
  if (x < 2) return -0.5 * x * x * x + 2.5 * x * x - 4 * x + 2;
  return 0;
}

struct Weights {
  int from = 0;
  std::vector<float> w;
};

std::vector<Weights> weightsFor(int in, int out, const std::string& method) {
  double step = static_cast<double>(in) / out, wide = std::max(step, 1.0);
  double reach = (method == "average" ? 0.5 : method == "lanczos" ? 3 : 2) * wide;
  std::vector<Weights> all(static_cast<size_t>(out));
  for (int o = 0; o < out; ++o) {
    double mid = (o + 0.5) * step;
    int from = std::max(0, static_cast<int>(std::floor(mid - reach))), to = std::min(in, static_cast<int>(std::ceil(mid + reach)));
    double sum = 0;
    Weights& w = all[static_cast<size_t>(o)];
    w.from = from;
    for (int i = from; i < to; ++i) {
      double v = 0;
      if (method == "average") v = std::max(0.0, std::min(i + 1.0, mid + reach) - std::max(static_cast<double>(i), mid - reach));
      else v = kernel(method, (i + 0.5 - mid) / wide);
      w.w.push_back(static_cast<float>(v));
      sum += v;
    }
    if (sum != 0)
      for (float& v : w.w) v = static_cast<float>(v / sum);
  }
  return all;
}

std::string resample(const std::string& px, int w, int h, int comps, int nw, int nh, const std::string& method) {
  std::vector<Weights> across = weightsFor(w, nw, method), down = weightsFor(h, nh, method);
  size_t rowOut = static_cast<size_t>(nw) * comps;
  std::vector<std::vector<float>> rows(static_cast<size_t>(h));
  const unsigned char* src = reinterpret_cast<const unsigned char*>(px.data());
  std::string out(rowOut * nh, '\0');
  int freed = 0;
  std::vector<float> sum(rowOut);
  for (int y = 0; y < nh; ++y) {
    const Weights& v = down[static_cast<size_t>(y)];
    for (; freed < v.from; ++freed) std::vector<float>().swap(rows[static_cast<size_t>(freed)]);
    std::fill(sum.begin(), sum.end(), 0.0f);
    for (size_t k = 0; k < v.w.size(); ++k) {
      std::vector<float>& row = rows[static_cast<size_t>(v.from) + k];
      if (row.empty()) {
        row.assign(rowOut, 0.0f);
        const unsigned char* line = src + (static_cast<size_t>(v.from) + k) * w * comps;
        for (int x = 0; x < nw; ++x) {
          const Weights& a = across[static_cast<size_t>(x)];
          for (size_t i = 0; i < a.w.size(); ++i)
            for (int c = 0; c < comps; ++c) row[static_cast<size_t>(x) * comps + c] += a.w[i] * line[(a.from + i) * comps + c];
        }
      }
      for (size_t i = 0; i < rowOut; ++i) sum[i] += v.w[k] * row[i];
    }
    for (size_t i = 0; i < rowOut; ++i) out[y * rowOut + i] = static_cast<char>(static_cast<unsigned char>(std::clamp(sum[i] + 0.5f, 0.0f, 255.0f)));
  }
  return out;
}

std::string bitsToGray(const std::string& bits, int w, int h) {
  size_t rowBytes = (static_cast<size_t>(w) + 7) / 8;
  std::string out(static_cast<size_t>(w) * h, '\0');
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x)
      if ((static_cast<unsigned char>(bits[y * rowBytes + x / 8]) >> (7 - x % 8)) & 1) out[static_cast<size_t>(y) * w + x] = '\xff';
  return out;
}

std::string grayToBits(const std::string& px, int w, int h) {
  size_t rowBytes = (static_cast<size_t>(w) + 7) / 8;
  std::string out(rowBytes * h, '\0');
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x)
      if (static_cast<unsigned char>(px[static_cast<size_t>(y) * w + x]) >= 128) out[y * rowBytes + x / 8] |= static_cast<char>(0x80 >> (x % 8));
  return out;
}

struct Placed {
  Obj image;
  double w = 0, h = 0;
  double seen[4] = {1, 1, 0, 0};
};

std::set<int> pagesOf(const FixupCtx& f) {
  std::set<int> wanted;
  for (size_t k = 0; k < f.pages.size(); ++k) wanted.insert(f.indexOf(k) + 1);
  return wanted;
}

std::map<QPDFObjGen, Placed> placedImages(Ctx& ctx, const std::set<int>& wanted, double margin, const std::string& box) {
  Events ev;
  gatherDocumentFacts(ctx, ev);
  gatherPageFacts(ctx, ev);
  std::map<QPDFObjGen, Placed> out;
  std::set<QPDFObjGen> elsewhere;
  for (const ImageEvent& e : ev.images) {
    Obj img = e.obj;
    if (e.inlineImg || !img.isStream() || !img.isIndirect()) continue;
    if (!wanted.empty() && !wanted.count(e.page)) {
      elsewhere.insert(img.getObjGen());
      continue;
    }
    Placed& p = out[img.getObjGen()];
    p.image = img;
    const Mat& m = e.x.ctm;
    p.w = std::max(p.w, std::hypot(m.a, m.b));
    p.h = std::max(p.h, std::hypot(m.c, m.d));
    Box clip = e.clip;
    if (!clip.valid) clip = {-1e9, -1e9, 1e9, 1e9, true};
    if (!box.empty() && box != "none") {
      for (const PageFacts& pf : ev.pages) {
        if (pf.page != e.page) continue;
        const Box& b = box == "media" ? pf.media : box == "crop" ? pf.crop : box == "bleed" ? pf.bleed : box == "trim" ? pf.trim : pf.art;
        if (!b.valid) continue;
        clip.x0 = std::max(clip.x0, b.x0);
        clip.y0 = std::max(clip.y0, b.y0);
        clip.x1 = std::min(clip.x1, b.x1);
        clip.y1 = std::min(clip.y1, b.y1);
      }
    }
    clip.x0 -= margin;
    clip.y0 -= margin;
    clip.x1 += margin;
    clip.y1 += margin;
    double det = m.a * m.d - m.b * m.c;
    if (std::fabs(det) < 1e-9 || e.x.inPattern || e.x.inType3) {
      p.seen[0] = p.seen[1] = 0;
      p.seen[2] = p.seen[3] = 1;
      continue;
    }
    std::vector<std::pair<double, double>> poly = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    auto cut = [&](int side) {
      auto dist = [&](const std::pair<double, double>& q) {
        double x = m.a * q.first + m.c * q.second + m.e, y = m.b * q.first + m.d * q.second + m.f;
        return side == 0 ? x - clip.x0 : side == 1 ? clip.x1 - x : side == 2 ? y - clip.y0 : clip.y1 - y;
      };
      std::vector<std::pair<double, double>> next;
      for (size_t i = 0; i < poly.size(); ++i) {
        const auto &a = poly[i], &b = poly[(i + 1) % poly.size()];
        double da = dist(a), db = dist(b);
        if (da >= 0) next.push_back(a);
        if ((da < 0) != (db < 0)) {
          double t = da / (da - db);
          next.push_back({a.first + (b.first - a.first) * t, a.second + (b.second - a.second) * t});
        }
      }
      poly = next;
    };
    for (int side = 0; side < 4 && !poly.empty(); ++side) cut(side);
    for (const auto& q : poly) {
      p.seen[0] = std::min(p.seen[0], q.first);
      p.seen[1] = std::min(p.seen[1], q.second);
      p.seen[2] = std::max(p.seen[2], q.first);
      p.seen[3] = std::max(p.seen[3], q.second);
    }
  }
  for (const QPDFObjGen& og : elsewhere) out.erase(og);
  return out;
}

std::string ppiText(double v) { return fmtFixed(v, 0) + " ppi"; }

std::string imagesText(int n) { return std::to_string(n) + (n == 1 ? " image" : " images"); }

void leftText(const FixupCtx& f, int n, const std::string& why) {
  if (n) f.ctx.issue("FIX_INCOMPLETE", f.fix.id + ": " + imagesText(n) + " " + why, false);
}

int qualityOf(const FixupCtx& f) {
  double q = f.has("quality") ? f.num("quality") : 85;
  return std::clamp(static_cast<int>(std::lround(q)), 1, 100);
}

bool resizeOne(Ctx& ctx, Obj image, double scale, const std::string& method, const std::string& codec, int quality) {
  Obj d = image.getDict();
  int w = intOf(d, "/Width"), h = intOf(d, "/Height");
  int nw = std::max(1, static_cast<int>(std::lround(w * scale))), nh = std::max(1, static_cast<int>(std::lround(h * scale)));
  if (nw == w && nh == h) return false;
  if (static_cast<long long>(nw) * nh > 100000000LL) return false;
  bool keep = codec.empty() || codec == "keep";
  if (isBitmap(d)) {
    std::string bits;
    if (!readBits(ctx, image, bits)) return false;
    std::string gray = resample(bitsToGray(bits, w, h), w, h, 1, nw, nh, method);
    writeBits(image, grayToBits(gray, nw, nh), nw, nh, keep ? codecOf(d) : codec);
    return true;
  }
  RawImage img;
  if (!readPixels(image, img)) return false;
  cutoutToStencil(ctx, image);
  std::string small = resample(img.samples, w, h, img.comps, nw, nh, method);
  return writePixels(image, small, nw, nh, img.comps, keep ? codecOf(d) : codec, quality);
}

struct Resolution {
  bool up = false;
  double target = 0, limit = 0;
  std::string kind{}, method = "bicubic", codec = "keep";
  int quality = 85;
};

int resizeImages(Ctx& ctx, const std::set<int>& pages, const Resolution& r, int& stuck) {
  int n = 0;
  std::set<QPDFObjGen> masksDone;
  for (auto& kv : placedImages(ctx, pages, 0, "none")) {
    Placed& p = kv.second;
    if (p.w <= 0.01 || p.h <= 0.01) continue;
    auto one = [&](Obj image, bool mask) {
      Obj d = image.getDict();
      int w = intOf(d, "/Width"), h = intOf(d, "/Height");
      if (w <= 0 || h <= 0) return true;
      if (!mask && (!kindWanted(r.kind, kindOf(d, isBitmap(d) ? 1 : channelsOf(image))) || (r.up && isBitmap(d) && r.kind.empty()))) return false;
      double ppi = std::max(w * 72.0 / p.w, h * 72.0 / p.h);
      if (r.up ? ppi >= r.limit : ppi <= r.limit) return true;
      if (d.getKey("/SMask").isStream() && d.getKey("/SMask").getDict().hasKey("/Matte")) {
        ++stuck;
        return true;
      }
      if (resizeOne(ctx, image, r.target / ppi, r.method, mask ? "keep" : r.codec, r.quality)) ++n;
      else ++stuck;
      return true;
    };
    if (!one(p.image, false)) continue;
    for (const char* k : {"/SMask", "/Mask"}) {
      Obj m = p.image.getDict().getKey(k);
      if (m.isStream() && !m.getDict().hasKey("/Matte") && masksDone.insert(m.getObjGen()).second) one(m, true);
    }
  }
  return n;
}

bool fixImageResolution(const FixupCtx& f) {
  Resolution r;
  r.up = f.fix.id == "image.upsample";
  r.target = f.num("target");
  r.limit = f.num(r.up ? "below" : "above");
  if (r.target <= 0) return true;
  if (r.up ? r.limit <= 0 : r.limit < r.target) r.limit = r.target;
  r.kind = f.str("kind");
  if (f.has("method")) r.method = f.str("method");
  if (f.has("compression")) r.codec = f.str("compression");
  r.quality = qualityOf(f);
  int stuck = 0, n = resizeImages(f.ctx, pagesOf(f), r, stuck);
  if (n) f.note((r.up ? "raised " : "reduced ") + imagesText(n) + " to " + ppiText(r.target));
  else if (!stuck) f.fail(std::string("no image is ") + (r.up ? "below " : "above ") + ppiText(r.limit));
  leftText(f, stuck, "could not be resampled");
  return true;
}

std::vector<Obj> allImages(Ctx& ctx) {
  std::vector<Obj> out;
  for (Obj o : ctx.pdf.getAllObjects())
    if (o.isStream() && nameIs(o.getDict().getKey("/Subtype"), "/Image")) out.push_back(o);
  return out;
}

size_t rawSize(Obj image) {
  try {
    return image.getRawStreamData()->getSize();
  } catch (...) {
    return 0;
  }
}

bool fixImageRecompress(const FixupCtx& f) {
  std::string only = f.str("from"), wanted = f.str("compression"), kind = f.str("kind");
  if (wanted.empty()) wanted = "jpeg";
  int n = 0, stuck = 0;
  std::vector<Obj> images = allImages(f.ctx);
  std::set<QPDFObjGen> wantedImages, masks;
  for (Obj image : images) {
    for (const char* k : {"/SMask", "/Mask"}) {
      if (image.getDict().getKey(k).isStream()) masks.insert(image.getDict().getKey(k).getObjGen());
    }
  }
  if (f.pages.size() != static_cast<size_t>(f.pageCount))
    for (auto& kv : placedImages(f.ctx, pagesOf(f), 0, "none")) wantedImages.insert(kv.first);
  for (Obj image : images) {
    if (f.pages.size() != static_cast<size_t>(f.pageCount) && !wantedImages.count(image.getObjGen())) continue;
    Obj d = image.getDict();
    std::string have = codecOf(d), codec = wanted;
    if (masks.count(image.getObjGen()) && (codec == "jpeg" || codec == "jpeg2000") && have == "zip") continue;
    if (!only.empty() && only != "any" && only != have) continue;
    if (isBitmap(d)) {
      if (!kindWanted(kind, "bitmap") || (codec != "ccitt_g4" && codec != "zip" && codec != "lossless") || (codec == have)) continue;
      if (codec == "lossless") codec = "ccitt_g4";
      if (codec == have) continue;
      std::string bits;
      if (readBits(f.ctx, image, bits)) {
        writeBits(image, bits, intOf(d, "/Width"), intOf(d, "/Height"), codec);
        ++n;
      } else {
        ++stuck;
      }
      continue;
    }
    if (codec == "lossless") codec = "zip";
    if (codec == "ccitt_g4") continue;
    if (codec == "zip" && have == "zip") {
      bool lzw = false;
      std::string flt = lastFilter(d);
      lzw = flt == "/LZWDecode" || flt == "/LZW" || flt == "/RunLengthDecode" || flt == "/RL" || flt.empty();
      if (!lzw) continue;
    }
    if (codec == "jpeg" && isIndexed(d) && only.empty()) continue;
    RawImage img;
    if (!readPixels(image, img)) {
      ++stuck;
      continue;
    }
    if (!kindWanted(kind, kindOf(d, img.comps))) continue;
    if (codec != "zip" && ((img.comps != 1 && img.comps != 3 && img.comps != 4) || std::min(img.width, img.height) < 8)) continue;
    if (codec == have || have == "zip") {
      std::string trial = codec == "jpeg" ? (img.comps == 4 ? encodeCmykJpeg(img.samples, img.width, img.height, qualityOf(f))
                                                            : encodeJpeg(img.samples, img.width, img.height, img.comps, qualityOf(f)))
                                          : encodeJpx(img.samples, img.width, img.height, img.comps, qualityOf(f));
      if (trial.empty() || trial.size() >= rawSize(image)) continue;
    }
    cutoutToStencil(f.ctx, image);
    if (writePixels(image, img.samples, img.width, img.height, img.comps, codec, qualityOf(f))) ++n;
  }
  static const std::map<std::string, std::string> names = {
      {"jpeg", "JPEG"}, {"jpeg2000", "JPEG 2000"}, {"zip", "ZIP"}, {"ccitt_g4", "CCITT Group 4"}, {"lossless", "lossless compression"}};
  if (n) f.note("stored " + imagesText(n) + " with " + (names.count(wanted) ? names.at(wanted) : wanted));
  else if (!stuck) f.fail("no image needed it");
  leftText(f, stuck, "could not be read");
  return true;
}

bool fixImageReduceDepth(const FixupCtx& f) {
  int n = 0, stuck = 0;
  for (Obj image : allImages(f.ctx)) {
    Obj d = image.getDict();
    std::string flt = lastFilter(d);
    if (flt == "/JPXDecode") {
      RawImage img;
      auto raw = image.getRawStreamData();
      if (jpxPrintDepthOk(std::string(reinterpret_cast<const char*>(raw->getBuffer()), raw->getSize()))) continue;
      if (readPixels(image, img) && writePixels(image, img.samples, img.width, img.height, img.comps, "jpeg2000", 100)) ++n;
      else ++stuck;
      continue;
    }
    if (intOf(d, "/BitsPerComponent", 8) != 16) continue;
    try {
      image.getStreamData(qpdf_dl_all);
    } catch (...) {
      ++stuck;
      continue;
    }
    if (reduceImageDepth(f.ctx, image)) ++n;
  }
  if (n) f.note("reduced " + imagesText(n) + " to 8 bits per colour");
  else if (!stuck) f.fail("no image has 16 bits per colour");
  leftText(f, stuck, "could not be read");
  return true;
}

bool fixImageExpandIndexed(const FixupCtx& f) {
  int n = 0, stuck = 0;
  for (Obj image : allImages(f.ctx)) {
    Obj d = image.getDict();
    if (!isIndexed(d)) continue;
    RawImage img;
    if (d.getKey("/Mask").isArray() || !readPixels(image, img) || !writePixels(image, img.samples, img.width, img.height, img.comps, "zip", 100)) ++stuck;
    else ++n;
  }
  if (n) f.note("wrote the colours of " + imagesText(n) + " directly instead of through a colour table");
  else if (!stuck) f.fail("no image uses a colour table");
  leftText(f, stuck, "could not be read");
  return true;
}

bool oneBitMask(Obj sm) {
  Obj md = sm.getDict(), f = md.getKey("/Filter"), dec = md.getKey("/Decode");
  if (f.isArray() && f.getArrayNItems()) f = f.getArrayItem(f.getArrayNItems() - 1);
  if (intOf(md, "/BitsPerComponent") != 1 && !nameIs(f, "/JBIG2Decode")) return false;
  if (!dec.isArray()) return true;
  if (dec.getArrayNItems() != 2) return false;
  double a = numOf(dec.getArrayItem(0), 0), b = numOf(dec.getArrayItem(1), 1);
  return (a == 0 && b == 1) || (a == 1 && b == 0);
}

void hardenSoftMasks(Ctx& ctx, int& replaced, int& removed) {
  std::map<QPDFObjGen, Obj> made;
  for (Obj image : allImages(ctx)) {
    Obj d = image.getDict();
    Obj sm = d.getKey("/SMask");
    if (!sm.isStream()) continue;
    auto it = made.find(sm.getObjGen());
    if (it == made.end()) {
      Obj mask = Obj::newNull();
      RawImage img;
      if (oneBitMask(sm)) {
        mask = sm.copyStream();
        Obj md = mask.getDict(), dec = md.getKey("/Decode");
        bool flipped = dec.isArray() && numOf(dec.getArrayItem(0), 0) == 1;
        for (const char* k : {"/ColorSpace", "/Matte", "/Decode", "/Intent"}) md.removeKey(k);
        if (!flipped) md.replaceKey("/Decode", Obj::parse("[1 0]"));
        md.replaceKey("/ImageMask", Obj::newBool(true));
        md.replaceKey("/BitsPerComponent", Obj::newInteger(1));
      } else if (readPixels(sm, img) && img.comps == 1) {
        size_t clear = 0, solid = 0;
        for (char c : img.samples) {
          unsigned char v = static_cast<unsigned char>(c);
          clear += v == 0;
          solid += v == 255;
        }
        if (solid == img.samples.size()) {
          mask = Obj::newBool(true);
        } else if (clear + solid == img.samples.size()) {
          for (char& c : img.samples) c = static_cast<char>(255 - static_cast<unsigned char>(c));
          mask = Obj::newStream(&ctx.pdf, "");
          Obj md = mask.getDict();
          md.replaceKey("/Type", Obj::newName("/XObject"));
          md.replaceKey("/Subtype", Obj::newName("/Image"));
          md.replaceKey("/ImageMask", Obj::newBool(true));
          md.replaceKey("/BitsPerComponent", Obj::newInteger(1));
          writeBits(mask, grayToBits(img.samples, img.width, img.height), img.width, img.height, "ccitt_g4");
          mask = ctx.pdf.makeIndirectObject(mask);
        }
      }
      it = made.emplace(sm.getObjGen(), mask).first;
    }
    if (it->second.isNull()) continue;
    d.removeKey("/SMask");
    d.removeKey("/Mask");
    if (it->second.isStream()) {
      d.replaceKey("/Mask", it->second);
      ++replaced;
    } else {
      ++removed;
    }
  }
}

bool fixImageHardMask(const FixupCtx& f) {
  int n = 0, removed = 0;
  hardenSoftMasks(f.ctx, n, removed);
  if (n) f.note("replaced the soft masks of " + imagesText(n) + " by plain masks; nothing in them was half transparent");
  if (removed) f.note("removed soft masks that hid nothing from " + imagesText(removed));
  if (!n && !removed) f.fail("every soft mask is really transparent");
  return true;
}

bool patchJpx(std::string& data) {
  auto rd = [&](size_t p) {
    return (static_cast<size_t>(static_cast<unsigned char>(data[p])) << 24) | (static_cast<size_t>(static_cast<unsigned char>(data[p + 1])) << 16) |
           (static_cast<size_t>(static_cast<unsigned char>(data[p + 2])) << 8) | static_cast<unsigned char>(data[p + 3]);
  };
  int best = 0;
  bool changed = false;
  std::function<void(size_t, size_t)> walk = [&](size_t p, size_t end) {
    while (p + 8 <= end) {
      size_t len = rd(p);
      std::string type = data.substr(p + 4, 4);
      if (len == 0) len = end - p;
      if (len < 8 || p + len > end || type == "jp2c") return;
      if (type == "jp2h") walk(p + 8, p + len);
      if (type == "colr" && len >= 11 && data[p + 10] == 1 && ++best > 1) {
        data[p + 10] = 2;
        changed = true;
      }
      p += len;
    }
  };
  walk(0, data.size());
  return changed;
}

bool fixImageRepairJpx(const FixupCtx& f) {
  int n = 0;
  for (Obj image : allImages(f.ctx)) {
    Obj d = image.getDict();
    if (!nameIs(d.getKey("/Filter"), "/JPXDecode") && !(d.getKey("/Filter").isArray() && d.getKey("/Filter").getArrayNItems() == 1 && lastFilter(d) == "/JPXDecode")) continue;
    auto raw = image.getRawStreamData();
    std::string data(reinterpret_cast<const char*>(raw->getBuffer()), raw->getSize());
    if (!patchJpx(data)) continue;
    image.replaceStreamData(data, d.getKey("/Filter"), d.getKey("/DecodeParms"));
    ++n;
  }
  if (n) f.note("marked one colour description as the best one in " + imagesText(n));
  else f.fail("no JPEG 2000 image needed it");
  return true;
}

bool fixImageCropHidden(const FixupCtx& f) {
  std::string kind = f.str("kind"), box = f.str("box");
  double margin = f.num("margin"), least = f.num("min_size");
  std::set<QPDFObjGen> helpers;
  for (Obj image : allImages(f.ctx)) {
    for (const char* k : {"/SMask", "/Mask"})
      if (image.getDict().getKey(k).isStream()) helpers.insert(image.getDict().getKey(k).getObjGen());
    if (image.getDict().getKey("/Alternates").isArray())
      for (Obj a : image.getDict().getKey("/Alternates").aitems())
        if (a.isDictionary() && a.getKey("/Image").isStream()) helpers.insert(a.getKey("/Image").getObjGen());
  }
  int n = 0, stuck = 0;
  long long saved = 0;
  for (auto& kv : placedImages(f.ctx, pagesOf(f), margin, box)) {
    Placed& p = kv.second;
    Obj image = p.image, d = image.getDict();
    int w = intOf(d, "/Width"), h = intOf(d, "/Height");
    if (w < 2 || h < 2 || std::min(w, h) < least || helpers.count(kv.first)) continue;
    if (p.seen[2] <= p.seen[0] || p.seen[3] <= p.seen[1]) {
      p.seen[0] = p.seen[1] = 0;
      p.seen[2] = 1.0 / w;
      p.seen[3] = 1.0 / h;
    }
    int x0 = std::clamp(static_cast<int>(std::floor(p.seen[0] * w + 1e-6)), 0, w - 1), x1 = std::clamp(static_cast<int>(std::ceil(p.seen[2] * w - 1e-6)), x0 + 1, w);
    int y0 = std::clamp(static_cast<int>(std::floor((1 - p.seen[3]) * h + 1e-6)), 0, h - 1), y1 = std::clamp(static_cast<int>(std::ceil((1 - p.seen[1]) * h - 1e-6)), y0 + 1, h);
    if (static_cast<double>(x1 - x0) * (y1 - y0) > 0.95 * w * h) continue;
    auto part = [&](Obj src, Obj dst) {
      Obj sd = src.getDict();
      int sw = intOf(sd, "/Width"), sh = intOf(sd, "/Height");
      if (sw != w || sh != h) return false;
      int cw = x1 - x0, ch = y1 - y0;
      if (isBitmap(sd)) {
        std::string bits;
        if (!readBits(f.ctx, src, bits)) return false;
        std::string gray = bitsToGray(bits, sw, sh), cut;
        for (int y = y0; y < y1; ++y) cut.append(gray, static_cast<size_t>(y) * sw + x0, static_cast<size_t>(cw));
        writeBits(dst, grayToBits(cut, cw, ch), cw, ch, codecOf(sd));
        return true;
      }
      RawImage img;
      if (sd.getKey("/Mask").isArray() || !readPixels(src, img)) return false;
      std::string cut;
      size_t row = static_cast<size_t>(sw) * img.comps;
      for (int y = y0; y < y1; ++y) cut.append(img.samples, y * row + static_cast<size_t>(x0) * img.comps, static_cast<size_t>(cw) * img.comps);
      return writePixels(dst, cut, cw, ch, img.comps, codecOf(sd), 95);
    };
    if (!kindWanted(kind, kindOf(d, familyIs(d.getKey("/ColorSpace"), "/DeviceGray", "/CalGray") ? 1 : 3))) continue;
    auto copyOf = [&](Obj src) {
      Obj c = Obj::newStream(&f.ctx.pdf, "");
      for (const std::string& k : src.getDict().getKeys())
        if (k != "/Length" && k != "/Filter" && k != "/DecodeParms") c.getDict().replaceKey(k, src.getDict().getKey(k));
      return f.ctx.pdf.makeIndirectObject(c);
    };
    size_t before = rawSize(image);
    Obj small = copyOf(image);
    bool ok = part(image, small);
    for (const char* k : {"/SMask", "/Mask"}) {
      Obj m = d.getKey(k);
      if (!ok || !m.isStream()) continue;
      Obj mc = copyOf(m);
      ok = part(m, mc);
      small.getDict().replaceKey(k, mc);
    }
    if (!ok) {
      ++stuck;
      continue;
    }
    std::string content = "q " + fmtFixed(static_cast<double>(x1 - x0) / w, 8) + " 0 0 " + fmtFixed(static_cast<double>(y1 - y0) / h, 8) + " " +
                          fmtFixed(static_cast<double>(x0) / w, 8) + " " + fmtFixed(static_cast<double>(h - y1) / h, 8) + " cm /Im Do Q";
    for (const std::string& k : d.getKeys()) d.removeKey(k);
    d.replaceKey("/Type", Obj::newName("/XObject"));
    d.replaceKey("/Subtype", Obj::newName("/Form"));
    d.replaceKey("/BBox", Obj::parse("[0 0 1 1]"));
    Obj res = Obj::parse("<< /XObject << >> >>");
    res.getKey("/XObject").replaceKey("/Im", small);
    d.replaceKey("/Resources", res);
    if (small.getDict().hasKey("/OC")) {
      d.replaceKey("/OC", small.getDict().getKey("/OC"));
      small.getDict().removeKey("/OC");
    }
    if (small.getDict().hasKey("/StructParent")) small.getDict().removeKey("/StructParent");
    image.replaceStreamData(content, Obj::newNull(), Obj::newNull());
    saved += static_cast<long long>(before) - static_cast<long long>(rawSize(small));
    ++n;
  }
  if (n) f.note("cut the hidden parts off " + imagesText(n) + (saved > 1024 ? ", " + std::to_string(saved / 1024) + " KB less" : ""));
  else if (!stuck) f.fail("no image has a hidden part worth removing");
  leftText(f, stuck, "could not be cut");
  return true;
}
}

void passImageResolution(Ctx& ctx) {
  if (ctx.opt.imageMaxPpi <= 0) return;
  Resolution r;
  r.target = ctx.opt.imageMaxPpi;
  r.limit = r.target * 1.05;
  int stuck = 0, n = resizeImages(ctx, {}, r, stuck);
  if (n) {
    ctx.issue("IMAGE_DOWNSAMPLED",
              "downsampled " + std::to_string(n) + " image(s) to at most " + std::to_string(static_cast<int>(r.target)) +
                  " ppi at their placed size",
              true);
  }
}

void softMasksToStencils(Ctx& ctx, int& replaced, int& removed) { hardenSoftMasks(ctx, replaced, removed); }

FixFn findImageFix(const std::string& id) {
  static const std::map<std::string, FixFn> table = {
      {"image.crop_hidden", fixImageCropHidden},     {"image.downsample", fixImageResolution}, {"image.expand_indexed", fixImageExpandIndexed},
      {"image.recompress", fixImageRecompress},      {"image.reduce_depth", fixImageReduceDepth}, {"image.repair_jpeg2000", fixImageRepairJpx},
      {"image.soft_mask_to_mask", fixImageHardMask}, {"image.upsample", fixImageResolution}};
  auto it = table.find(id);
  return it == table.end() ? nullptr : it->second;
}

void storeFlattened(Ctx& ctx, QPDFObjectHandle image, std::string& samples, int width, int height, int comps, bool lossy) {
  const std::string& codec = ctx.flattenPacking.codec;
  if (codec.empty() || codec == "automatic" || !writePixels(image, samples, width, height, comps, codec, ctx.flattenPacking.quality)) {
    storePixels(image, samples, width, height, comps, lossy);
  }
}
}
