#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <map>
#include <set>
#include "images.hh"

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFWriter.hh>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "limits.hh"
#include "passes.hh"
#include "util.hh"

namespace pdfa {
namespace {
int componentsForSpace(QPDFObjectHandle cs, QPDFObjectHandle* indexedBase,
                       QPDFObjectHandle* indexedLookup, int* hival, int depth = 0);

int componentsForName(const std::string& name) {
  if (name == "/DeviceGray" || name == "/CalGray" || name == "/G") return 1;
  if (name == "/DeviceRGB" || name == "/CalRGB" || name == "/RGB") return 3;
  if (name == "/DeviceCMYK" || name == "/CMYK") return 4;
  return 0;
}

int componentsForSpace(QPDFObjectHandle cs, QPDFObjectHandle* indexedBase,
                       QPDFObjectHandle* indexedLookup, int* hival, int depth) {
  if (depth > kMaxColorSpaceNest) return 0;
  if (cs.isName()) return componentsForName(cs.getName());
  if (!cs.isArray() || cs.getArrayNItems() < 1) return 0;
  std::string family = nameOf(cs.getArrayItem(0));
  if (family == "/ICCBased" && cs.getArrayNItems() >= 2) {
    QPDFObjectHandle prof = cs.getArrayItem(1);
    if (prof.isStream() && prof.getDict().getKey("/N").isInteger()) {
      return static_cast<int>(prof.getDict().getKey("/N").getIntValue());
    }
    return 0;
  }
  if ((family == "/Indexed" || family == "/I") && cs.getArrayNItems() >= 4) {
    if (indexedBase) *indexedBase = cs.getArrayItem(1);
    if (indexedLookup) *indexedLookup = cs.getArrayItem(3);
    if (hival && cs.getArrayItem(2).isInteger()) {
      *hival = static_cast<int>(cs.getArrayItem(2).getIntValue());
    }
    return -1;
  }
  if (family == "/CalRGB" || family == "/Lab") return 3;
  if (family == "/CalGray") return 1;
  if (family == "/DeviceN" && cs.getArrayNItems() >= 2 && cs.getArrayItem(1).isArray()) {
    return cs.getArrayItem(1).getArrayNItems();
  }
  if (family == "/Separation") return 1;
  return 0;
}

std::string expandBits(const std::string& in, int width, int height, int comps, int bpc) {
  std::string out;
  out.reserve(static_cast<size_t>(width) * height * comps);
  size_t rowBytes = (static_cast<size_t>(width) * comps * bpc + 7) / 8;
  if (bpc == 8) {
    size_t rows = std::min(static_cast<size_t>(height), in.size() / std::max<size_t>(rowBytes, 1));
    return in.substr(0, rows * rowBytes);
  }
  for (int y = 0; y < height; ++y) {
    size_t rowStart = y * rowBytes;
    if (rowStart + rowBytes > in.size()) break;
    const unsigned char* row = reinterpret_cast<const unsigned char*>(in.data()) + rowStart;
    int total = width * comps;
    for (int i = 0; i < total; ++i) {
      unsigned v = 0;
      if (bpc == 8) {
        v = row[i];
      } else if (bpc == 1) {
        v = ((row[i / 8] >> (7 - i % 8)) & 1) * 255;
      } else if (bpc == 2) {
        v = ((row[i / 4] >> ((3 - i % 4) * 2)) & 3) * 85;
      } else if (bpc == 4) {
        v = ((row[i / 2] >> ((1 - i % 2) * 4)) & 15) * 17;
      } else if (bpc == 16) {
        v = row[i * 2];
      }
      out += static_cast<char>(v);
    }
  }
  return out;
}

void applyDecode(std::string& samples, QPDFObjectHandle decode, int comps) {
  if (!decode.isArray() || decode.getArrayNItems() < comps * 2) return;
  std::vector<double> lo(comps), hi(comps);
  bool identity = true;
  for (int c = 0; c < comps; ++c) {
    lo[c] = numOf(decode.getArrayItem(c * 2), 0);
    hi[c] = numOf(decode.getArrayItem(c * 2 + 1), 1);
    if (lo[c] != 0.0 || hi[c] != 1.0) identity = false;
  }
  if (identity) return;
  for (size_t i = 0; i < samples.size(); ++i) {
    int c = static_cast<int>(i % comps);
    double v = static_cast<unsigned char>(samples[i]) / 255.0;
    double mapped = lo[c] + v * (hi[c] - lo[c]);
    int out = static_cast<int>(std::lround(mapped * 255.0));
    samples[i] = static_cast<char>(std::clamp(out, 0, 255));
  }
}
}

namespace {
std::vector<std::string> filterList(QPDFObjectHandle d) {
  std::vector<std::string> names;
  QPDFObjectHandle f = d.getKey("/Filter");
  if (f.isName()) names.push_back(f.getName());
  if (f.isArray()) {
    for (int i = 0; i < f.getArrayNItems(); ++i) names.push_back(nameOf(f.getArrayItem(i)));
  }
  return names;
}

bool specialDecodeBytes(QPDFObjectHandle image, const std::vector<std::string>& filters,
                        std::string& out, std::string& err) {
  std::string raw;
  try {
    auto buf = image.getRawStreamData();
    raw.assign(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
  } catch (...) {
    err = "stream unreadable";
    return false;
  }
  for (size_t i = 0; i + 1 < filters.size(); ++i) {
    if (filters[i] == "/FlateDecode" || filters[i] == "/Fl") {
      std::string inflated;
      if (!inflateData(raw, inflated)) {
        err = "flate prefix failed";
        return false;
      }
      raw = std::move(inflated);
    } else if (filters[i] == "/ASCII85Decode" || filters[i] == "/A85" || filters[i] == "/ASCIIHexDecode" ||
               filters[i] == "/AHx") {
      try {
        QPDFObjectHandle tmp = QPDFObjectHandle::newStream(&image.getQPDF(), raw);
        tmp.getDict().replaceKey("/Filter", QPDFObjectHandle::newName(filters[i]));
        auto b = tmp.getStreamData(qpdf_dl_specialized);
        raw.assign(reinterpret_cast<const char*>(b->getBuffer()), b->getSize());
      } catch (...) {
        err = "ascii prefix failed";
        return false;
      }
    } else {
      err = "unsupported filter chain " + filters[i];
      return false;
    }
  }
  out = std::move(raw);
  return true;
}
}

namespace {
bool throughPalette(QPDFObjectHandle indexedBase, QPDFObjectHandle lookup, const std::string& indices, RawImage& out) {
  int baseComps = componentsForSpace(indexedBase, nullptr, nullptr, nullptr, 1);
  if (baseComps <= 0) {
    out.error = "unsupported indexed base space";
    return false;
  }
  std::string table;
  if (lookup.isString()) {
    table = lookup.getStringValue();
  } else if (lookup.isStream()) {
    try {
      auto buf = lookup.getStreamData(qpdf_dl_all);
      table.assign(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
    } catch (...) {
      out.error = "indexed lookup not decodable";
      return false;
    }
  } else {
    out.error = "missing indexed lookup";
    return false;
  }
  std::string expanded;
  expanded.reserve(indices.size() * baseComps);
  for (unsigned char idx : indices) {
    size_t off = static_cast<size_t>(idx) * baseComps;
    for (int c = 0; c < baseComps; ++c) {
      expanded += off + c < table.size() ? table[off + c] : '\0';
    }
  }
  out.samples = std::move(expanded);
  out.comps = baseComps;
  return true;
}
}

RawImage decodeImage(QPDFObjectHandle image) {
  RawImage out;
  QPDFObjectHandle d = image.getDict();
  {
    std::vector<std::string> filters = filterList(d);
    std::string terminal = filters.empty() ? std::string() : filters.back();
    if (terminal == "/JPXDecode") {
      std::string bytes, err;
      if (!specialDecodeBytes(image, filters, bytes, err)) {
        out.error = err;
        return out;
      }
      std::string alpha;
      QPDFObjectHandle cs = d.getKey("/ColorSpace");
      bool indexed = cs.isArray() && cs.getArrayNItems() == 4 && (nameIs(cs.getArrayItem(0), "/Indexed") || nameIs(cs.getArrayItem(0), "/I"));
      RawImage img = decodeJpxData(bytes, alpha, indexed);
      if (indexed && img.ok) img.ok = img.comps == 1 && throughPalette(cs.getArrayItem(1), cs.getArrayItem(3), std::string(img.samples), img);
      return img;
    }
    if (terminal == "/DCTDecode" || terminal == "/DCT") {
      std::string bytes, err;
      if (!specialDecodeBytes(image, filters, bytes, err)) {
        out.error = err;
        return out;
      }
      RawImage img = decodeDctData(bytes);
      if (img.ok) applyDecode(img.samples, d.getKey("/Decode"), img.comps);
      return img;
    }
  }
  int width = d.getKey("/Width").isInteger() ? static_cast<int>(d.getKey("/Width").getIntValue()) : 0;
  int height = d.getKey("/Height").isInteger() ? static_cast<int>(d.getKey("/Height").getIntValue()) : 0;
  int bpc = d.getKey("/BitsPerComponent").isInteger()
                ? static_cast<int>(d.getKey("/BitsPerComponent").getIntValue())
                : 8;
  if (width <= 0 || height <= 0 || static_cast<long long>(width) * height > kMaxImagePixels) {
    out.error = "unsupported image dimensions";
    return out;
  }
  if (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16) {
    out.error = "unsupported bit depth";
    return out;
  }
  QPDFObjectHandle indexedBase = QPDFObjectHandle::newNull();
  QPDFObjectHandle lookup = QPDFObjectHandle::newNull();
  int hival = 0;
  int comps = componentsForSpace(d.getKey("/ColorSpace"), &indexedBase, &lookup, &hival);
  bool isMask = d.getKey("/ImageMask").isBool() && d.getKey("/ImageMask").getBoolValue();
  if (!isMask && ((comps < 1 && comps != -1) || comps > 32 ||
                  static_cast<long long>(width) * height * std::max(comps, 4) > kMaxImageSamples)) {
    out.error = "unsupported component count";
    return out;
  }
  if (isMask) {
    out.error = "stencil mask";
    return out;
  }
  if (comps == 0) {
    out.error = "unsupported color space";
    return out;
  }
  std::string raw;
  try {
    auto buf = image.getStreamData(qpdf_dl_all);
    raw.assign(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
  } catch (...) {
    out.error = "stream not decodable";
    return out;
  }
  if (comps == -1) {
    size_t needIdx = ((static_cast<size_t>(width) * bpc + 7) / 8) * height;
    if (raw.size() < needIdx) {
      out.error = "truncated indexed image data";
      return out;
    }
    std::string indices = expandBits(raw, width, height, 1, bpc);
    int step = bpc < 8 ? 255 / ((1 << bpc) - 1) : 1;
    if (step > 1) for (char& c : indices) c = static_cast<char>(static_cast<unsigned char>(c) / step);
    if (!throughPalette(indexedBase, lookup, indices, out)) return out;
  } else {
    size_t expected = ((static_cast<size_t>(width) * comps * bpc + 7) / 8) * height;
    if (raw.size() < expected) {
      out.error = "truncated image data";
      return out;
    }
    out.samples = expandBits(raw, width, height, comps, bpc);
    out.comps = comps;
    applyDecode(out.samples, d.getKey("/Decode"), comps);
  }
  out.width = width;
  out.height = height;
  out.ok = true;
  return out;
}

namespace {
bool imageUnusable(Ctx& ctx, bool mustSucceed, const char* code, const std::string& detail) {
  if (mustSucceed) {
    ctx.fatal(code, detail);
    return false;
  }
  ctx.issueMerged("IMAGE_KEPT_UNDECODABLE", detail + "; the image was kept unchanged", false);
  return true;
}
}

std::string predicted(const std::string& px, size_t row, int bpp) {
  std::string out;
  size_t rows = row ? px.size() / row : 0;
  out.reserve(px.size() + rows);
  std::string best, trial(row, '\0');
  for (size_t y = 0; y < rows; ++y) {
    const unsigned char* cur = reinterpret_cast<const unsigned char*>(px.data()) + y * row;
    const unsigned char* up = y ? cur - row : nullptr;
    long bestCost = -1;
    int bestKind = 0;
    for (int kind : {0, 1, 2, 4}) {
      long cost = 0;
      for (size_t i = 0; i < row; ++i) {
        int a = i >= static_cast<size_t>(bpp) ? cur[i - bpp] : 0, b = up ? up[i] : 0, c = up && i >= static_cast<size_t>(bpp) ? up[i - bpp] : 0;
        int guess = 0;
        if (kind == 1) guess = a;
        if (kind == 2) guess = b;
        if (kind == 4) {
          int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
          guess = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
        }
        signed char v = static_cast<signed char>(cur[i] - guess);
        trial[i] = static_cast<char>(v);
        cost += std::abs(static_cast<int>(v));
      }
      if (bestCost < 0 || cost < bestCost) {
        bestCost = cost;
        bestKind = kind;
        best = trial;
      }
    }
    out += static_cast<char>(bestKind);
    out += best;
  }
  return out;
}

void cutoutToStencil(Ctx& ctx, QPDFObjectHandle image) {
  QPDFObjectHandle d = image.getDict(), ranges = d.getKey("/Mask"), cs = d.getKey("/ColorSpace");
  if (!ranges.isArray()) return;
  d.removeKey("/Mask");
  QPDFObjectHandle copy = image.copyStream();
  for (const char* k : {"/Decode", "/SMask"}) copy.getDict().removeKey(k);
  if (cs.isArray() && cs.getArrayNItems() && (nameIs(cs.getArrayItem(0), "/Indexed") || nameIs(cs.getArrayItem(0), "/I"))) {
    copy.getDict().replaceKey("/ColorSpace", QPDFObjectHandle::newName("/DeviceGray"));
  }
  RawImage raw = decodeImage(copy);
  if (!raw.ok || ranges.getArrayNItems() < raw.comps * 2) return;
  int bits = static_cast<int>(numOf(d.getKey("/BitsPerComponent"), 8)), top = bits < 8 ? (1 << bits) - 1 : 255;
  std::vector<std::pair<int, int>> keep;
  for (int c = 0; c < raw.comps; ++c) {
    int lo = static_cast<int>(numOf(ranges.getArrayItem(c * 2), 0)), hi = static_cast<int>(numOf(ranges.getArrayItem(c * 2 + 1), 0));
    keep.push_back(bits == 16 ? std::make_pair(lo >> 8, hi >> 8) : std::make_pair(lo, hi));
  }
  size_t row = (static_cast<size_t>(raw.width) + 7) / 8;
  std::string out(row * raw.height, '\0');
  const unsigned char* px = reinterpret_cast<const unsigned char*>(raw.samples.data());
  for (int y = 0; y < raw.height; ++y) {
    for (int x = 0; x < raw.width; ++x, px += raw.comps) {
      bool gone = true;
      for (int c = 0; gone && c < raw.comps; ++c) {
        int v = px[c] * top / 255;
        gone = v >= keep[c].first && v <= keep[c].second;
      }
      if (gone) out[y * row + x / 8] = static_cast<char>(out[y * row + x / 8] | (0x80 >> (x % 8)));
    }
  }
  QPDFObjectHandle stencil = QPDFObjectHandle::newStream(&ctx.pdf, out);
  stencil.replaceDict(QPDFObjectHandle::parse("<</Type /XObject /Subtype /Image /ImageMask true /BitsPerComponent 1>>"));
  stencil.replaceStreamData(flateCompress(out), QPDFObjectHandle::newName("/FlateDecode"), QPDFObjectHandle::newNull());
  stencil.getDict().replaceKey("/Width", QPDFObjectHandle::newInteger(raw.width));
  stencil.getDict().replaceKey("/Height", QPDFObjectHandle::newInteger(raw.height));
  d.replaceKey("/Mask", ctx.pdf.makeIndirectObject(stencil));
}

bool storePixels(QPDFObjectHandle image, const RawImage& img, bool lossy, size_t sourceBytes) {
  QPDFObjectHandle d = image.getDict();
  std::string data;
  auto jpeg = [&](int quality) {
    return img.comps == 4 ? encodeCmykJpeg(img.samples, img.width, img.height, quality)
                          : encodeJpeg(img.samples, img.width, img.height, img.comps, quality);
  };
  if (lossy && (img.comps == 1 || img.comps == 3 || img.comps == 4)) {
    data = jpeg(92);
    if (sourceBytes && data.size() > 4 * sourceBytes) data = jpeg(80);
  }
  for (const char* k : {"/Filter", "/DecodeParms", "/Decode", "/SMaskInData"}) d.removeKey(k);
  if (!data.empty()) {
    image.replaceStreamData(data, QPDFObjectHandle::newName("/DCTDecode"), QPDFObjectHandle::newNull());
  } else {
    data = flateCompress(predicted(img.samples, static_cast<size_t>(img.width) * img.comps, img.comps));
    if (!lossy && sourceBytes > 4096 && data.size() / 4 > sourceBytes) {
      storePixels(image, img, true, sourceBytes);
      return true;
    }
    QPDFObjectHandle p = QPDFObjectHandle::newDictionary();
    p.replaceKey("/Predictor", QPDFObjectHandle::newInteger(15));
    p.replaceKey("/Colors", QPDFObjectHandle::newInteger(img.comps));
    p.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(8));
    p.replaceKey("/Columns", QPDFObjectHandle::newInteger(img.width));
    image.replaceStreamData(data, QPDFObjectHandle::newName("/FlateDecode"), p);
    image.setFilterOnWrite(false);
  }
  d.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(8));
  d.replaceKey("/Width", QPDFObjectHandle::newInteger(img.width));
  d.replaceKey("/Height", QPDFObjectHandle::newInteger(img.height));
  return lossy;
}

void storePixels(QPDFObjectHandle image, std::string& samples, int width, int height, int comps, bool lossy) {
  RawImage img;
  img.width = width;
  img.height = height;
  img.comps = comps;
  img.samples.swap(samples);
  storePixels(image, img, lossy && static_cast<size_t>(width) * height > 262144);
}

void blankImage(Ctx& ctx, QPDFObjectHandle image) {
  bool soft = false, hard = false;
  for (QPDFObjectHandle o : ctx.pdf.getAllObjects()) {
    if (!o.isStream()) continue;
    soft = soft || o.getDict().getKey("/SMask").isSameObjectAs(image);
    hard = hard || o.getDict().getKey("/Mask").isSameObjectAs(image);
  }
  QPDFObjectHandle d = image.getDict();
  for (const char* k : {"/Filter", "/DecodeParms", "/ColorSpace", "/Decode", "/ImageMask", "/SMask", "/Mask", "/Matte", "/SMaskInData", "/Alternates", "/Intent"}) d.removeKey(k);
  d.replaceKey("/Width", QPDFObjectHandle::newInteger(1));
  d.replaceKey("/Height", QPDFObjectHandle::newInteger(1));
  d.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(soft ? 8 : 1));
  if (soft) d.replaceKey("/ColorSpace", QPDFObjectHandle::newName("/DeviceGray"));
  else d.replaceKey("/ImageMask", QPDFObjectHandle::newBool(true));
  image.replaceStreamData(std::string(1, hard ? '\0' : '\xff'), QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull());
}

bool drawsPhotos(QPDFObjectHandle resources) {
  if (!resources.isDictionary() || !resources.getKey("/XObject").isDictionary()) return false;
  for (auto& x : resources.getKey("/XObject").getDictAsMap()) {
    if (!x.second.isStream()) continue;
    std::string f = x.second.getDict().getKey("/Filter").unparse();
    if (f.find("/DCTDecode") != std::string::npos || f.find("/JPXDecode") != std::string::npos) return true;
  }
  return false;
}

bool jpxIsLossy(const std::string& raw) {
  size_t at = raw.find("\xFF\x4F\xFF\x51");
  if (at == std::string::npos) return false;
  for (size_t p = at + 2; p + 14 <= raw.size();) {
    unsigned char mark = static_cast<unsigned char>(raw[p + 1]);
    if (static_cast<unsigned char>(raw[p]) != 0xFF || mark == 0x90) return false;
    if (mark == 0x52) return raw[p + 13] == 0;
    p += 2 + ((static_cast<unsigned char>(raw[p + 2]) << 8) | static_cast<unsigned char>(raw[p + 3]));
  }
  return false;
}

bool transcodeJpxImage(Ctx& ctx, QPDFObjectHandle image, bool mustSucceed) {
  if (ctx.opt.verifyOnly && ctx.isA() && ctx.part == 1) {
    ctx.issueMerged("JPX_IMAGE_NOTED", "JPEG2000 image found; PDF/A-1 sets no rule on it, so it is reported for information only", false);
    return true;
  }
  QPDFObjectHandle d = image.getDict();
  QPDFObjectHandle filters = d.getKey("/Filter");
  bool jpxOnly = nameIs(filters, "/JPXDecode") ||
                 (filters.isArray() && filters.getArrayNItems() == 1 &&
                  nameIs(filters.getArrayItem(0), "/JPXDecode"));
  if (!jpxOnly) {
    return imageUnusable(ctx, mustSucceed, "JPX_UNREADABLE", "JPEG2000 image with chained filters cannot be transcoded");
  }
  std::string raw;
  try {
    auto buf = image.getRawStreamData();
    raw.assign(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
  } catch (...) {
    return imageUnusable(ctx, mustSucceed, "JPX_UNREADABLE", "JPEG2000 image data unreadable");
  }
  std::string alpha;
  RawImage img = decodeJpxData(raw, alpha);
  if (!img.ok && !ctx.opt.verifyOnly && img.error.find("unsupported") == std::string::npos) {
    blankImage(ctx, image);
    ctx.issueMerged("JPX_NONCONFORMING", "took out a JPEG2000 image whose data no reader can decode", true);
    return true;
  }
  if (!img.ok) {
    return imageUnusable(ctx, mustSucceed, "JPX_UNREADABLE", "JPEG2000 image could not be transcoded (" + img.error + ")");
  }
  size_t pixelCount = static_cast<size_t>(img.width) * img.height;
  if (alpha.size() < pixelCount) alpha.clear();
  if (!alpha.empty()) {
    bool cmyk = img.comps == 4;
    size_t pixels = pixelCount;
    for (size_t p = 0; p < pixels; ++p) {
      unsigned a = static_cast<unsigned char>(alpha[p]);
      for (int c = 0; c < img.comps; ++c) {
        unsigned v = static_cast<unsigned char>(img.samples[p * img.comps + c]);
        unsigned bg = cmyk ? 0 : 255;
        img.samples[p * img.comps + c] = static_cast<char>((v * a + bg * (255 - a) + 127) / 255);
      }
    }
    ctx.issue("TRANSPARENCY_FLATTENED",
              "composited JPEG2000 alpha channel over white during transcode", true);
  }
  bool lossy = storePixels(image, img, jpxIsLossy(raw), raw.size());
  const char* cs = img.comps == 1 ? "/DeviceGray" : (img.comps == 4 ? "/DeviceCMYK" : "/DeviceRGB");
  d.replaceKey("/ColorSpace", QPDFObjectHandle::newName(cs));
  ctx.issue("JPX_TRANSCODED", std::string("re-encoded JPEG2000 image as ") + (lossy ? "JPEG" : "lossless Flate"), true);
  return true;
}

bool jpxDeviceCmyk(QPDFObjectHandle image) {
  if (!nameIs(image.getDict().getKey("/Filter"), "/JPXDecode")) return false;
  std::string data;
  try {
    auto buf = image.getRawStreamData();
    data.assign(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
  } catch (...) {
    return false;
  }
  size_t i = data.find("colr");
  return i != std::string::npos && i + 11 <= data.size() && data[i + 4] == 1 &&
         data.compare(i + 7, 4, std::string("\0\0\0\x0c", 4)) == 0;
}

bool jpxPrintDepthOk(const std::string& data) {
  size_t i = data.find("ihdr");
  if (i == std::string::npos || i + 15 > data.size()) return false;
  unsigned char b = static_cast<unsigned char>(data[i + 14]);
  if (b == 0xFF) {
    size_t j = data.find("bpcc");
    if (j == std::string::npos || j + 5 > data.size()) return false;
    b = static_cast<unsigned char>(data[j + 4]);
  }
  int depth = (b & 0x7F) + 1;
  return depth == 1 || depth == 8 || depth == 16;
}

void retagDctColorSpace(Ctx& ctx, QPDFObjectHandle image) {
  QPDFObjectHandle d = image.getDict();
  if (ctx.isX() && !ctx.opt.verifyOnly) completeImageData(ctx, image);
  if (d.getKey("/ImageMask").isBool() && d.getKey("/ImageMask").getBoolValue()) return;
  std::vector<std::string> f = filterList(d);
  if (f.size() != 1 || (f[0] != "/DCTDecode" && f[0] != "/DCT")) return;
  int comps = componentsForSpace(d.getKey("/ColorSpace"), nullptr, nullptr, nullptr);
  if (comps <= 0) return;
  std::string raw;
  try {
    auto buf = image.getRawStreamData();
    raw.assign(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
  } catch (...) {
    return;
  }
  int nf = 0, jh = 0, jw = 0;
  for (size_t p = 2; p + 10 < raw.size();) {
    if (static_cast<unsigned char>(raw[p]) != 0xFF) {
      ++p;
      continue;
    }
    unsigned char m = static_cast<unsigned char>(raw[p + 1]);
    if (m == 0xFF || m == 0x01 || (m >= 0xD0 && m <= 0xD8)) {
      ++p;
      continue;
    }
    if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
      nf = static_cast<unsigned char>(raw[p + 9]);
      jh = (static_cast<unsigned char>(raw[p + 5]) << 8) | static_cast<unsigned char>(raw[p + 6]);
      jw = (static_cast<unsigned char>(raw[p + 7]) << 8) | static_cast<unsigned char>(raw[p + 8]);
      break;
    }
    if (m == 0xD9 || m == 0xDA) break;
    size_t len = (static_cast<unsigned char>(raw[p + 2]) << 8) | static_cast<unsigned char>(raw[p + 3]);
    p += 2 + len;
  }
  bool sizeWrong = jw > 0 && jh > 0 &&
      (!d.getKey("/Width").isInteger() || d.getKey("/Width").getIntValue() != jw ||
       !d.getKey("/Height").isInteger() || d.getKey("/Height").getIntValue() != jh);
  if (sizeWrong || ctx.isX() || ctx.isE()) {
    RawImage img = decodeDctData(raw);
    if (!img.ok && ctx.isX()) {
      ctx.issueMerged("JPEG_DATA_UNREADABLE", ctx.opt.verifyOnly ? "the data of a JPEG image cannot be decoded" : "took out a JPEG image whose data no reader can decode", true);
      if (!ctx.opt.verifyOnly) blankImage(ctx, image);
      return;
    }
    if (img.ok && img.damaged) {
      std::string jpeg = img.comps == 4 ? encodeCmykJpeg(img.samples, img.width, img.height, 95)
                                        : encodeJpeg(img.samples, img.width, img.height, img.comps, 95);
      if (!jpeg.empty()) {
        image.replaceStreamData(jpeg, QPDFObjectHandle::newName("/DCTDecode"), QPDFObjectHandle::newNull());
        d.replaceKey("/Width", QPDFObjectHandle::newInteger(img.width));
        d.replaceKey("/Height", QPDFObjectHandle::newInteger(img.height));
        d.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(8));
        d.replaceKey("/ColorSpace", QPDFObjectHandle::newName(img.comps == 1 ? "/DeviceGray" : img.comps == 3 ? "/DeviceRGB" : "/DeviceCMYK"));
        d.removeKey("/Decode");
        ctx.issue("JPEG_DATA_REPAIRED", "re-encoded a JPEG image whose compressed data was damaged, keeping the pixels a reader recovers from it", true);
        return;
      }
    }
  }
  if (sizeWrong) {
    d.replaceKey("/Width", QPDFObjectHandle::newInteger(jw));
    d.replaceKey("/Height", QPDFObjectHandle::newInteger(jh));
    ctx.issue("IMAGE_SIZE_CORRECTED", "set the declared size of a JPEG image to the " +
                  std::to_string(jw) + " x " + std::to_string(jh) + " pixels it actually holds", true);
  }
  if (nf == comps || (nf != 1 && nf != 3 && nf != 4)) return;
  d.replaceKey("/ColorSpace", QPDFObjectHandle::newName(nf == 1 ? "/DeviceGray" : nf == 3 ? "/DeviceRGB" : "/DeviceCMYK"));
  d.removeKey("/Decode");
  ctx.issue("IMAGE_COLORSPACE_RETAGGED", "set the colour space of a JPEG image to match its " + std::to_string(nf) + " component(s)", true);
}

bool reduceImageDepth(Ctx& ctx, QPDFObjectHandle image) {
  QPDFObjectHandle d = image.getDict();
  std::string raw;
  try {
    auto buf = image.getStreamData(qpdf_dl_all);
    raw.assign(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
  } catch (...) {
    ctx.fatal("IMAGE_DEPTH_UNSUPPORTED", "16-bit image data could not be decoded");
    return false;
  }
  if (raw.size() % 2) raw.pop_back();
  std::string out(raw.size() / 2, '\0');
  for (size_t i = 0; i < out.size(); ++i) out[i] = raw[i * 2];
  image.replaceStreamData(flateCompress(out), QPDFObjectHandle::newName("/FlateDecode"),
                          QPDFObjectHandle::newNull());
  d.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(8));
  QPDFObjectHandle mask = d.getKey("/Mask");
  if (mask.isArray()) {
    QPDFObjectHandle scaled = QPDFObjectHandle::newArray();
    for (int i = 0; i < mask.getArrayNItems(); ++i) {
      QPDFObjectHandle v = mask.getArrayItem(i);
      scaled.appendItem(v.isInteger() ? QPDFObjectHandle::newInteger(v.getIntValue() >> 8) : v);
    }
    d.replaceKey("/Mask", scaled);
  }
  ctx.issue("IMAGE_DEPTH_REDUCED", "reduced a 16-bit image to 8 bits per component, as PDF 1.4 allows", true);
  return true;
}

bool repackImageBits(QPDFObjectHandle image, int target) {
  QPDFObjectHandle d = image.getDict();
  int width = d.getKey("/Width").isInteger() ? static_cast<int>(d.getKey("/Width").getIntValue()) : 0;
  int height = d.getKey("/Height").isInteger() ? static_cast<int>(d.getKey("/Height").getIntValue()) : 0;
  int bpc = d.getKey("/BitsPerComponent").isInteger() ? static_cast<int>(d.getKey("/BitsPerComponent").getIntValue()) : 0;
  QPDFObjectHandle cs = d.getKey("/ColorSpace");
  bool mask = target == 1 || (d.getKey("/ImageMask").isBool() && d.getKey("/ImageMask").getBoolValue());
  bool indexed = cs.isArray() && cs.getArrayNItems() >= 1 && (nameIs(cs.getArrayItem(0), "/Indexed") || nameIs(cs.getArrayItem(0), "/I"));
  QPDFObjectHandle base, lookup;
  int hival = 0;
  int comps = mask || indexed ? 1 : componentsForSpace(cs, &base, &lookup, &hival);
  if (width <= 0 || height <= 0 || bpc < 1 || bpc > 16 || comps <= 0 ||
      static_cast<long long>(width) * height * comps > kMaxImagePixels) {
    return false;
  }
  std::string raw;
  try {
    auto buf = image.getStreamData(qpdf_dl_specialized);
    raw.assign(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
  } catch (...) {
    return false;
  }
  size_t rowBits = static_cast<size_t>(width) * comps * bpc;
  size_t rowBytes = (rowBits + 7) / 8;
  if (raw.size() < rowBytes * height) raw.resize(rowBytes * height, '\0');
  unsigned maxIn = (1u << bpc) - 1;
  size_t outRow = target == 1 ? (static_cast<size_t>(width) + 7) / 8 : static_cast<size_t>(width) * comps;
  std::string out(outRow * height, '\0');
  for (int y = 0; y < height; ++y) {
    const unsigned char* row = reinterpret_cast<const unsigned char*>(raw.data()) + y * rowBytes;
    for (int i = 0; i < width * comps; ++i) {
      unsigned v = 0;
      size_t bit = static_cast<size_t>(i) * bpc;
      for (int b = 0; b < bpc; ++b, ++bit) v = (v << 1) | ((row[bit / 8] >> (7 - bit % 8)) & 1);
      if (target == 1) {
        if (v * 2 > maxIn) out[y * outRow + i / 8] = static_cast<char>(out[y * outRow + i / 8] | (0x80 >> (i % 8)));
      } else {
        out[y * outRow + i] = static_cast<char>(indexed ? std::min(v, 255u) : (v * 255 + maxIn / 2) / maxIn);
      }
    }
  }
  image.replaceStreamData(flateCompress(out), QPDFObjectHandle::newName("/FlateDecode"), QPDFObjectHandle::newNull());
  d.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(target));
  return true;
}

bool reencodeJbig2Image(Ctx& ctx, QPDFObjectHandle image, bool mustSucceed) {
  QPDFObjectHandle d = image.getDict();
  int width = d.getKey("/Width").isInteger() ? static_cast<int>(d.getKey("/Width").getIntValue()) : 0;
  int height = d.getKey("/Height").isInteger() ? static_cast<int>(d.getKey("/Height").getIntValue()) : 0;
  if (!ctx.opt.renderPdf || width <= 0 || height <= 0) {
    return imageUnusable(ctx, mustSucceed, "JBIG2_NOT_ALLOWED", "JBIG2 images are not allowed at this level and this build cannot decode them");
  }
  std::string pdf;
  try {
    QPDF tiny;
    tiny.emptyPDF();
    QPDFObjectHandle copy = tiny.copyForeignObject(image);
    QPDFObjectHandle res = QPDFObjectHandle::parse("<< /XObject << >> >>");
    res.getKey("/XObject").replaceKey("/Im0", copy);
    std::string content = "q " + std::to_string(width) + " 0 0 " + std::to_string(height) + " 0 0 cm /Im0 Do Q";
    QPDFObjectHandle page = QPDFObjectHandle::parse("<< /Type /Page >>");
    page.replaceKey("/MediaBox", QPDFObjectHandle::parse("[0 0 " + std::to_string(width) + " " + std::to_string(height) + "]"));
    page.replaceKey("/Resources", res);
    page.replaceKey("/Contents", tiny.newStream(content));
    QPDFPageDocumentHelper(tiny).addPage(QPDFPageObjectHelper(tiny.makeIndirectObject(page)), false);
    QPDFWriter w(tiny);
    w.setOutputMemory();
    w.write();
    auto buf = w.getBufferSharedPointer();
    pdf.assign(reinterpret_cast<const char*>(buf->getBuffer()), buf->getSize());
  } catch (...) {
    return imageUnusable(ctx, mustSucceed, "JBIG2_NOT_ALLOWED", "a JBIG2 image could not be prepared for re-encoding");
  }
  int w = 0, h = 0;
  std::string rgb;
  if (!ctx.opt.renderPdf(pdf, 72.0, w, h, rgb) || w != width || h != height ||
      rgb.size() < static_cast<size_t>(w) * h * 3) {
    return imageUnusable(ctx, mustSucceed, "JBIG2_NOT_ALLOWED", "a JBIG2 image could not be decoded for re-encoding");
  }
  size_t rowBytes = (static_cast<size_t>(w) + 7) / 8;
  std::string bits(rowBytes * h, '\0');
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      size_t o = (static_cast<size_t>(y) * w + x) * 3;
      int gray = (static_cast<unsigned char>(rgb[o]) + static_cast<unsigned char>(rgb[o + 1]) +
                  static_cast<unsigned char>(rgb[o + 2])) / 3;
      if (gray >= 128) bits[y * rowBytes + x / 8] |= static_cast<char>(0x80 >> (x % 8));
    }
  }
  image.replaceStreamData(flateCompress(bits), QPDFObjectHandle::newName("/FlateDecode"),
                          QPDFObjectHandle::newNull());
  d.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(1));
  d.removeKey("/Decode");
  ctx.issue("JBIG2_REENCODED", "re-encoded a JBIG2 image losslessly as Flate for print exchange", true);
  return true;
}

bool flattenImageSMask(Ctx& ctx, QPDFObjectHandle image) {
  QPDFObjectHandle d = image.getDict();
  QPDFObjectHandle mask = d.getKey("/SMask");
  if (!mask.isStream()) return true;

  RawImage m = decodeImage(mask);
  if (!m.ok || m.comps != 1) {
    ctx.fatal("TRANSPARENCY_P1",
              "image soft mask cannot be flattened (" + (m.ok ? "not grayscale" : m.error) +
                  "); target PDF/A-2 or 3");
    return false;
  }

  bool opaque = true;
  for (unsigned char v : m.samples) {
    if (v != 0xFF) {
      opaque = false;
      break;
    }
  }
  if (opaque) {
    d.removeKey("/SMask");
    ctx.issue("SMASK_OPAQUE_REMOVED", "removed fully opaque soft mask (no visual change)", true);
    return true;
  }

  RawImage img = decodeImage(image);
  if (!img.ok) {
    ctx.fatal("TRANSPARENCY_P1",
              "image with soft mask cannot be flattened (" + img.error + "); target PDF/A-2 or 3");
    return false;
  }

  {
    QPDFObjectHandle cs = d.getKey("/ColorSpace");
    QPDFObjectHandle base = QPDFObjectHandle::newNull();
    int hv = 0;
    int declared = componentsForSpace(cs, &base, nullptr, &hv);
    if (declared == -1) {
      int baseComps = componentsForSpace(base, nullptr, nullptr, nullptr, 1);
      if (base.isArray() && nameOf(base.getArrayItem(0)) == "/ICCBased" &&
          baseComps == img.comps) {
        d.replaceKey("/ColorSpace", base);
      } else {
        const char* n = img.comps == 1 ? "/DeviceGray"
                                       : (img.comps == 4 ? "/DeviceCMYK" : "/DeviceRGB");
        d.replaceKey("/ColorSpace", QPDFObjectHandle::newName(n));
      }
    } else if (declared != img.comps) {
      const char* n = img.comps == 1 ? "/DeviceGray"
                                     : (img.comps == 4 ? "/DeviceCMYK" : "/DeviceRGB");
      d.replaceKey("/ColorSpace", QPDFObjectHandle::newName(n));
    }
  }

  bool cmyk = img.comps == 4;
  size_t pixels = static_cast<size_t>(img.width) * img.height;
  for (size_t p = 0; p < pixels; ++p) {
    size_t mx = p % img.width;
    size_t my = p / img.width;
    size_t sx = mx * m.width / img.width;
    size_t sy = my * m.height / img.height;
    unsigned a = static_cast<unsigned char>(m.samples[sy * m.width + sx]);
    for (int c = 0; c < img.comps; ++c) {
      unsigned v = static_cast<unsigned char>(img.samples[p * img.comps + c]);
      unsigned bg = cmyk ? 0 : 255;
      unsigned outV = (v * a + bg * (255 - a) + 127) / 255;
      img.samples[p * img.comps + c] = static_cast<char>(outV);
    }
  }

  QPDFObjectHandle was = d.getKey("/Filter");
  if (was.isArray() && was.getArrayNItems()) was = was.getArrayItem(was.getArrayNItems() - 1);
  storePixels(image, img, nameIs(was, "/DCTDecode") && img.samples.size() > 262144u * img.comps);
  d.removeKey("/SMask");
  ctx.issue("TRANSPARENCY_FLATTENED",
            "composited image soft mask over white background (visual difference possible if "
            "content lies underneath)",
            true);
  return true;
}

namespace {

class InlineKeyFilter : public QPDFObjectHandle::TokenFilter {
 public:
  void handleToken(const QPDFTokenizer::Token& t) override {
    if (!open) {
      writeToken(t);
      open = t.isWord("BI");
      return;
    }
    if (!t.isWord("ID")) {
      if (t.getType() != QPDFTokenizer::tt_comment) text += t.getRawValue();
      return;
    }
    write(settled());
    writeToken(t);
    text.clear();
    open = false;
  }
  void handleEOF() override { write(text); }

 private:
  std::string settled() const {
    static const std::pair<const char*, const char*> kNames[] = {
        {"/BPC", "/BitsPerComponent"}, {"/CS", "/ColorSpace"}, {"/D", "/Decode"}, {"/DP", "/DecodeParms"},
        {"/F", "/Filter"}, {"/H", "/Height"}, {"/IM", "/ImageMask"}, {"/I", "/Interpolate"},
        {"/L", "/Length"}, {"/W", "/Width"}};
    QPDFObjectHandle d;
    try {
      d = QPDFObjectHandle::parse("<<" + text + ">>");
    } catch (...) {
      return text;
    }
    bool twice = false;
    for (const auto& n : kNames) {
      if (!d.isDictionary() || !d.hasKey(n.first) || !d.hasKey(n.second)) continue;
      d.removeKey(n.second);
      twice = true;
    }
    if (!twice) return text;
    std::string out = "\n";
    for (const std::string& k : d.getKeys()) out += k + " " + d.getKey(k).unparse() + "\n";
    return out;
  }
  bool open = false;
  std::string text;
};

}

void externalizeInlineImagesOnce(std::vector<QPDFPageObjectHelper>& pages, size_t minSize) {
  auto hasInline = [](QPDFObjectHandle s) {
    try {
      auto b = s.getStreamData(qpdf_dl_specialized);
      std::string d(reinterpret_cast<const char*>(b->getBuffer()), b->getSize());
      return d.find("BI") != std::string::npos && d.find("ID") != std::string::npos;
    } catch (...) {
      return true;
    }
  };
  auto fits = [](QPDFObjectHandle owner, QPDFObjectHandle content) {
    size_t n = 0;
    try {
      auto b = content.getStreamData(qpdf_dl_specialized);
      std::string d(reinterpret_cast<const char*>(b->getBuffer()), b->getSize());
      for (size_t i = d.find("BI"); i != std::string::npos; i = d.find("BI", i + 2)) {
        bool before = i == 0 || std::isspace(static_cast<unsigned char>(d[i - 1]));
        bool after = i + 2 < d.size() && (std::isspace(static_cast<unsigned char>(d[i + 2])) || d[i + 2] == '/');
        if (before && after) ++n;
      }
    } catch (...) {
    }
    QPDFObjectHandle res = owner.isStream() ? owner.getDict().getKey("/Resources") : owner.getKey("/Resources");
    QPDFObjectHandle xo = res.isDictionary() ? res.getKey("/XObject") : QPDFObjectHandle::newNull();
    return n + (xo.isDictionary() ? xo.getKeys().size() : 0) <= 4095;
  };
  std::set<QPDFObjGen> seen;
  std::vector<QPDFObjectHandle> stack;
  for (auto& ph : pages) {
    QPDFObjectHandle page = ph.getObjectHandle();
    QPDFObjectHandle all = QPDFObjectHandle::newStream(&page.getQPDF());
    try {
      std::string joined;
      for (auto& c : ph.getPageContents()) {
        auto b = c.getStreamData(qpdf_dl_specialized);
        joined.append(reinterpret_cast<const char*>(b->getBuffer()), b->getSize());
        joined.push_back('\n');
      }
      all.replaceStreamData(joined, QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull());
      if (fits(page, all)) {
        if (joined.find("BI") != std::string::npos) ph.addContentTokenFilter(std::make_shared<InlineKeyFilter>());
        ph.externalizeInlineImages(minSize, true);
      }
    } catch (...) {
    }
    stack.push_back(ph.getAttribute("/Resources", false));
  }
  while (!stack.empty()) {
    QPDFObjectHandle res = stack.back();
    stack.pop_back();
    std::vector<QPDFObjectHandle> holders;
    for (const char* key : {"/XObject", "/Pattern"}) {
      QPDFObjectHandle dict = res.isDictionary() ? res.getKey(key) : QPDFObjectHandle::newNull();
      for (const std::string& k : dict.isDictionary() ? dict.getKeys() : std::set<std::string>()) holders.push_back(dict.getKey(k));
    }
    for (QPDFObjectHandle f : holders) {
      if (!f.isStream() || !(nameIs(f.getDict().getKey("/Subtype"), "/Form") || f.getDict().getKey("/PatternType").isInteger())) continue;
      if (f.isIndirect() && !seen.insert(f.getObjGen()).second) continue;
      if (hasInline(f) && fits(f, f)) {
        bool pattern = !f.getDict().hasKey("/Subtype");
        if (pattern) f.getDict().replaceKey("/Subtype", QPDFObjectHandle::newName("/Form"));
        try {
          f.addTokenFilter(std::make_shared<InlineKeyFilter>());
          QPDFPageObjectHelper(f).externalizeInlineImages(minSize, true);
        } catch (...) {
        }
        if (pattern) f.getDict().removeKey("/Subtype");
      }
      stack.push_back(f.getDict().getKey("/Resources"));
    }
    QPDFObjectHandle fonts = res.isDictionary() ? res.getKey("/Font") : QPDFObjectHandle::newNull();
    for (const std::string& k : fonts.isDictionary() ? fonts.getKeys() : std::set<std::string>()) {
      QPDFObjectHandle fnt = fonts.getKey(k);
      if (!fnt.isDictionary() || !nameIs(fnt.getKey("/Subtype"), "/Type3")) continue;
      if (fnt.isIndirect() && !seen.insert(fnt.getObjGen()).second) continue;
      QPDFObjectHandle procs = fnt.getKey("/CharProcs");
      for (const std::string& g : procs.isDictionary() ? procs.getKeys() : std::set<std::string>()) {
        QPDFObjectHandle proc = procs.getKey(g);
        if (!proc.isStream() || !hasInline(proc)) continue;
        QPDFObjectHandle fres = fnt.getKey("/Resources");
        if (!fres.isDictionary()) fres = res.isDictionary() ? res.shallowCopy() : QPDFObjectHandle::newDictionary();
        if (!fres.isIndirect()) fres = fnt.getQPDF().makeIndirectObject(fres);
        fnt.replaceKey("/Resources", fres);
        QPDFObjectHandle pd = proc.getDict();
        QPDFObjectHandle ownRes = pd.getKey("/Resources");
        pd.replaceKey("/Subtype", QPDFObjectHandle::newName("/Form"));
        pd.replaceKey("/Resources", fres);
        try {
          if (fits(proc, proc)) {
            proc.addTokenFilter(std::make_shared<InlineKeyFilter>());
            QPDFPageObjectHelper(proc).externalizeInlineImages(minSize, true);
          }
        } catch (...) {
        }
        pd.removeKey("/Subtype");
        if (pd.getKey("/Resources").isDictionary()) fnt.replaceKey("/Resources", pd.getKey("/Resources"));
        if (ownRes.isNull()) pd.removeKey("/Resources");
        else pd.replaceKey("/Resources", ownRes);
      }
      stack.push_back(fnt.getKey("/Resources"));
    }
  }
}

namespace {
void markDeep(GraphicsUse& u, QPDFObjectHandle o, int depth) {
  if (depth > kMaxColorSpaceNest || !o.isInitialized() || o.isNull() || u.has(o)) return;
  if (!o.isArray() && !o.isDictionary() && !o.isStream()) return;
  u.add(o);
  if (o.isArray() && o.getArrayNItems() >= 2 && nameIs(o.getArrayItem(0), "/ICCBased") && o.getArrayItem(1).isStream() &&
      !u.has(o.getArrayItem(1))) {
    u.iccProfiles.push_back(o.getArrayItem(1));
  }
  if (o.isArray()) {
    for (int i = 0; i < o.getArrayNItems(); ++i) markDeep(u, o.getArrayItem(i), depth + 1);
  } else {
    QPDFObjectHandle d = o.isStream() ? o.getDict() : o;
    for (const std::string& k : d.getKeys()) {
      if (k != "/Length" && k != "/Metadata") markDeep(u, d.getKey(k), depth + 1);
    }
  }
}

thread_local bool* tPaintTransparent = nullptr;
thread_local bool tInGlyph = false;

struct AlphaState {
  bool alpha = false, blend = false, mask = false;
  bool any() const { return alpha || blend || mask; }
};

class UseWalker : public QPDFObjectHandle::ParserCallbacks {
 public:
  UseWalker(GraphicsUse& u, QPDFObjectHandle res, QPDFObjectHandle pageRes, int depth, std::set<QPDFObjGen>& active,
            AlphaState st)
      : u(u), res(res), pageRes(pageRes), depth(depth), active(active), st(st) {}

  static void walk(GraphicsUse& u, QPDFObjectHandle holder, QPDFObjectHandle res, QPDFObjectHandle pageRes, int depth,
                   std::set<QPDFObjGen>& active, AlphaState st = AlphaState()) {
    if (depth > kMaxContentNest) return;
    if (holder.isIndirect() && !active.insert(holder.getObjGen()).second) return;
    if (!res.isDictionary()) res = QPDFObjectHandle::newDictionary();
    if (res.getKey("/ColorSpace").isDictionary()) {
      QPDFObjectHandle csd = res.getKey("/ColorSpace");
      for (const char* k : {"/DefaultRGB", "/DefaultCMYK", "/DefaultGray"}) markDeep(u, csd.getKey(k), 0);
    }
    UseWalker w(u, res, pageRes, depth, active, st);
    try {
      if (holder.isStream()) holder.parseAsContents(&w);
      else QPDFPageObjectHelper(holder).parseContents(&w);
    } catch (...) {
    }
    if (holder.isIndirect()) active.erase(holder.getObjGen());
  }

  static void walkForm(GraphicsUse& u, QPDFObjectHandle form, QPDFObjectHandle pageRes, int depth,
                       std::set<QPDFObjGen>& active, AlphaState st = AlphaState()) {
    if (!form.isStream()) return;
    u.add(form);
    QPDFObjectHandle d = form.getDict();
    QPDFObjectHandle grp = d.getKey("/Group");
    if (grp.isDictionary()) {
      u.add(grp);
      markDeep(u, grp.getKey("/CS"), 0);
    }
    walk(u, form, d.getKey("/Resources"), pageRes, depth + 1, active, st);
  }

  void handleObject(QPDFObjectHandle obj) override {
    if (obj.isInlineImage()) {
      QPDFObjectHandle dict = QPDFObjectHandle::newDictionary();
      for (size_t i = 0; i + 1 < ops.size(); i += 2) {
        if (ops[i].isName()) dict.replaceKey(ops[i].getName(), ops[i + 1]);
      }
      for (const char* k : {"/CS", "/ColorSpace"}) {
        QPDFObjectHandle cs = dict.getKey(k);
        if (cs.isName()) markDeep(u, lookup("/ColorSpace", cs.getName()), 0);
        else markDeep(u, cs, 0);
      }
      u.inlineImages.push_back(dict);
      painted(false);
      ops.clear();
      return;
    }
    if (!obj.isOperator()) {
      ops.push_back(obj);
      return;
    }
    std::string op = obj.getOperatorValue();
    if (op == "ID") return;
    QPDFObjectHandle last = ops.empty() ? QPDFObjectHandle::newNull() : ops.back();
    static const std::set<std::string> kPaint = {"f", "F", "f*", "B", "B*", "b", "b*", "S", "s", "Tj", "TJ", "'", "\"", "sh"};
    if (kPaint.count(op)) painted(false);
    if (op == "q") {
      fonts.push_back(font);
      states.push_back(st);
    } else if (op == "Q" && !fonts.empty()) {
      font = fonts.back();
      fonts.pop_back();
      st = states.back();
      states.pop_back();
    } else if (op == "Tf" && ops.size() >= 2 && ops[ops.size() - 2].isName()) {
      font = lookup("/Font", ops[ops.size() - 2].getName());
    } else if (op == "Tj" || op == "TJ" || op == "'" || op == "\"") {
      useFont();
    } else if (op == "gs" && last.isName()) {
      QPDFObjectHandle gs = lookup("/ExtGState", last.getName());
      if (gs.isDictionary()) {
        u.add(gs);
        if (gs.hasKey("/CA") || gs.hasKey("/ca")) {
          st.alpha = numOf(gs.getKey("/CA"), 1.0) < 1.0 - 1e-6 || numOf(gs.getKey("/ca"), 1.0) < 1.0 - 1e-6;
        }
        if (gs.hasKey("/BM")) {
          QPDFObjectHandle bm = gs.getKey("/BM");
          std::string n = bm.isArray() && bm.getArrayNItems() > 0 ? nameOf(bm.getArrayItem(0)) : nameOf(bm);
          st.blend = !n.empty() && n != "/Normal" && n != "/Compatible";
        }
        if (gs.hasKey("/SMask")) st.mask = gs.getKey("/SMask").isDictionary();
      }
    } else if ((op == "cs" || op == "CS") && last.isName()) {
      markDeep(u, lookup("/ColorSpace", last.getName()), 0);
    } else if (op == "sh" && last.isName()) {
      QPDFObjectHandle sh = lookup("/Shading", last.getName());
      u.add(sh);
      markDeep(u, (sh.isStream() ? sh.getDict() : sh).isDictionary() ? (sh.isStream() ? sh.getDict() : sh).getKey("/ColorSpace") : QPDFObjectHandle::newNull(), 0);
    } else if ((op == "scn" || op == "SCN") && last.isName()) {
      QPDFObjectHandle pat = lookup("/Pattern", last.getName());
      if ((pat.isStream() || pat.isDictionary()) && !u.has(pat)) {
        u.add(pat);
        QPDFObjectHandle pd = pat.isStream() ? pat.getDict() : pat;
        QPDFObjectHandle sh = pd.getKey("/Shading");
        if (sh.isStream() || sh.isDictionary()) {
          u.add(sh);
          QPDFObjectHandle shd = sh.isStream() ? sh.getDict() : sh;
          markDeep(u, shd.getKey("/ColorSpace"), 0);
        }
        if (pat.isStream() && !pd.hasKey("/Shading")) walk(u, pat, pd.getKey("/Resources"), pageRes, depth + 1, active);
      }
    } else if (op == "Do" && last.isName()) {
      QPDFObjectHandle xo = lookup("/XObject", last.getName());
      if (xo.isStream() && !u.has(xo)) {
        QPDFObjectHandle d = xo.getDict();
        std::string sub = nameOf(d.getKey("/Subtype"));
        if (sub == "/Form") {
          QPDFObjectHandle grp = d.getKey("/Group");
          painted(grp.isDictionary() && nameIs(grp.getKey("/S"), "/Transparency"));
          walkForm(u, xo, pageRes, depth, active, st);
        } else {
          u.add(xo);
          if (sub == "/Image") useImage(xo, 0);
        }
      } else if (xo.isStream() && nameIs(xo.getDict().getKey("/Subtype"), "/Form")) {
        QPDFObjectHandle grp = xo.getDict().getKey("/Group");
        painted(grp.isDictionary() && nameIs(grp.getKey("/S"), "/Transparency"));
      }
      if (xo.isStream() && nameIs(xo.getDict().getKey("/Subtype"), "/Image")) {
        QPDFObjectHandle d = xo.getDict();
        QPDFObjectHandle f = d.getKey("/Filter");
        bool jpx = nameIs(f, "/JPXDecode") || (f.isArray() && f.getArrayNItems() > 0 && nameIs(f.getArrayItem(f.getArrayNItems() - 1), "/JPXDecode"));
        painted(d.getKey("/SMask").isStream() || (jpx && numOf(d.getKey("/SMaskInData"), 0) > 0));
      }
    }
    ops.clear();
  }

  void handleEOF() override {}

 private:
  QPDFObjectHandle lookup(const char* cat, const std::string& name) {
    for (QPDFObjectHandle r : {res, pageRes}) {
      QPDFObjectHandle d = r.isDictionary() ? r.getKey(cat) : QPDFObjectHandle::newNull();
      if (d.isDictionary() && d.hasKey(name) && !d.getKey(name).isNull()) return d.getKey(name);
    }
    static const std::set<std::string> kBuiltin = {"/DeviceRGB", "/DeviceCMYK", "/DeviceGray", "/Pattern",
                                                   "/RGB", "/CMYK", "/G", "/I", "/Indexed"};
    if (tInGlyph && !(std::string(cat) == "/ColorSpace" && kBuiltin.count(name))) u.glyphUndefined = true;
    return QPDFObjectHandle::newNull();
  }

  void painted(bool self) {
    if (tPaintTransparent && (self || st.any())) *tPaintTransparent = true;
  }

  void useImage(QPDFObjectHandle img, int level) {
    if (level > 2) return;
    QPDFObjectHandle d = img.getDict();
    markDeep(u, d.getKey("/ColorSpace"), 0);
    QPDFObjectHandle sm = d.getKey("/SMask");
    if (sm.isStream() && !u.has(sm)) {
      u.add(sm);
      useImage(sm, level + 1);
    }
    QPDFObjectHandle mk = d.getKey("/Mask");
    if (mk.isStream() && !u.has(mk)) {
      u.add(mk);
      u.maskImages.push_back(mk);
    }
  }

  void useFont() {
    if (!font.isDictionary() || u.has(font)) return;
    u.add(font);
    if (!nameIs(font.getKey("/Subtype"), "/Type3")) return;
    QPDFObjectHandle procs = font.getKey("/CharProcs");
    QPDFObjectHandle fres = font.getKey("/Resources");
    for (const std::string& g : procs.isDictionary() ? procs.getKeys() : std::set<std::string>()) {
      QPDFObjectHandle proc = procs.getKey(g);
      if (!proc.isStream()) continue;
      u.add(proc);
      QPDFObjectHandle own = proc.getDict().getKey("/Resources");
      bool saved = tInGlyph;
      tInGlyph = true;
      walk(u, proc, own.isDictionary() ? own : fres, pageRes, depth + 1, active);
      tInGlyph = saved;
    }
  }

  GraphicsUse& u;
  QPDFObjectHandle res;
  QPDFObjectHandle pageRes;
  int depth;
  std::set<QPDFObjGen>& active;
  QPDFObjectHandle font;
  std::vector<QPDFObjectHandle> fonts;
  std::vector<QPDFObjectHandle> ops;
  AlphaState st;
  std::vector<AlphaState> states;
};
}

GraphicsUse collectGraphicsUse(QPDF& pdf) {
  GraphicsUse u;
  std::set<QPDFObjGen> active;
  for (auto& ph : QPDFPageDocumentHelper(pdf).getAllPages()) {
    QPDFObjectHandle page = ph.getObjectHandle();
    QPDFObjectHandle res = ph.getAttribute("/Resources", false);
    bool transparent = false;
    tPaintTransparent = &transparent;
    QPDFObjectHandle grp = page.getKey("/Group");
    if (grp.isDictionary()) {
      u.add(grp);
      markDeep(u, grp.getKey("/CS"), 0);
    }
    UseWalker::walk(u, page, res, res, 0, active);
    QPDFObjectHandle annots = page.getKey("/Annots");
    for (int i = 0; annots.isArray() && i < annots.getArrayNItems(); ++i) {
      QPDFObjectHandle ap = annots.getArrayItem(i).isDictionary() ? annots.getArrayItem(i).getKey("/AP") : QPDFObjectHandle::newNull();
      QPDFObjectHandle abm = annots.getArrayItem(i).isDictionary() ? annots.getArrayItem(i).getKey("/BM") : QPDFObjectHandle::newNull();
      if (abm.isName() && abm.getName() != "/Normal") transparent = true;
      for (const char* k : {"/N", "/D", "/R"}) {
        QPDFObjectHandle e = ap.isDictionary() ? ap.getKey(k) : QPDFObjectHandle::newNull();
        std::vector<QPDFObjectHandle> streams;
        if (e.isStream()) streams.push_back(e);
        for (const std::string& s : e.isDictionary() ? e.getKeys() : std::set<std::string>()) {
          if (e.getKey(s).isStream()) streams.push_back(e.getKey(s));
        }
        for (QPDFObjectHandle st : streams) {
          if (!u.has(st)) UseWalker::walkForm(u, st, res, -1, active);
        }
      }
    }
    tPaintTransparent = nullptr;
    u.pageTransparent.push_back(transparent);
  }
  return u;
}
}
