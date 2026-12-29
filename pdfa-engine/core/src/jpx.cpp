#include <cmath>
#include <openjpeg.h>

#include <cstring>
#include <string>
#include <vector>

#include "images.hh"
#include "limits.hh"
#include "util.hh"

namespace pdfa {
namespace {
struct MemStream {
  const unsigned char* data;
  size_t size;
  size_t pos;
};

std::string withoutTlm(const std::string& in) {
  const unsigned char* b = reinterpret_cast<const unsigned char*>(in.data());
  size_t n = in.size();
  size_t cs = std::string::npos;
  size_t boxLenAt = std::string::npos;
  bool boxLen64 = false;
  if (n >= 2 && b[0] == 0xFF && b[1] == 0x4F) {
    cs = 0;
  } else {
    size_t p = 0;
    while (p + 8 <= n) {
      unsigned long long len = (static_cast<unsigned long long>(b[p]) << 24) | (b[p + 1] << 16) | (b[p + 2] << 8) | b[p + 3];
      size_t hdr = 8;
      if (len == 1 && p + 16 <= n) {
        len = 0;
        for (int i = 0; i < 8; ++i) len = (len << 8) | b[p + 8 + i];
        hdr = 16;
      }
      if (std::memcmp(b + p + 4, "jp2c", 4) == 0) {
        cs = p + hdr;
        if (len != 0) {
          boxLenAt = hdr == 16 ? p + 8 : p;
          boxLen64 = hdr == 16;
        }
        break;
      }
      if (len == 0 || len < hdr || p + len > n) break;
      p += static_cast<size_t>(len);
    }
  }
  if (cs == std::string::npos || cs + 4 > n || b[cs] != 0xFF || b[cs + 1] != 0x4F) return in;
  std::string out = in.substr(0, cs + 2);
  size_t p = cs + 2;
  size_t removed = 0;
  while (p + 4 <= n) {
    if (b[p] != 0xFF) return in;
    unsigned marker = b[p + 1];
    if (marker == 0x90 || marker == 0x93 || marker == 0xD9) break;
    size_t segLen = (static_cast<size_t>(b[p + 2]) << 8) | b[p + 3];
    if (segLen < 2 || p + 2 + segLen > n) return in;
    if (marker == 0x55) removed += 2 + segLen;
    else out.append(in, p, 2 + segLen);
    p += 2 + segLen;
  }
  if (!removed) return in;
  out.append(in, p, std::string::npos);
  if (boxLenAt != std::string::npos) {
    unsigned long long len = 0;
    int bytes = boxLen64 ? 8 : 4;
    for (int i = 0; i < bytes; ++i) len = (len << 8) | static_cast<unsigned char>(out[boxLenAt + i]);
    len -= removed;
    for (int i = bytes - 1; i >= 0; --i) {
      out[boxLenAt + i] = static_cast<char>(len & 0xFF);
      len >>= 8;
    }
  }
  return out;
}

OPJ_SIZE_T memRead(void* buffer, OPJ_SIZE_T bytes, void* user) {
  MemStream* ms = static_cast<MemStream*>(user);
  if (ms->pos >= ms->size) return static_cast<OPJ_SIZE_T>(-1);
  size_t n = std::min(static_cast<size_t>(bytes), ms->size - ms->pos);
  std::memcpy(buffer, ms->data + ms->pos, n);
  ms->pos += n;
  return n;
}

OPJ_OFF_T memSkip(OPJ_OFF_T bytes, void* user) {
  MemStream* ms = static_cast<MemStream*>(user);
  OPJ_OFF_T target = static_cast<OPJ_OFF_T>(ms->pos) + bytes;
  if (target < 0 || static_cast<size_t>(target) > ms->size) return -1;
  ms->pos = static_cast<size_t>(target);
  return bytes;
}

OPJ_BOOL memSeek(OPJ_OFF_T bytes, void* user) {
  MemStream* ms = static_cast<MemStream*>(user);
  if (bytes < 0 || static_cast<size_t>(bytes) > ms->size) return OPJ_FALSE;
  ms->pos = static_cast<size_t>(bytes);
  return OPJ_TRUE;
}
}

namespace {
RawImage decodeJpxDataAt(const std::string& data, std::string& alphaOut, bool indices);
}

RawImage decodeJpxData(const std::string& rawData, std::string& alphaOut, bool indices) {
  RawImage out = decodeJpxDataAt(rawData, alphaOut, indices);
  if (out.ok || rawData.size() < 16) return out;
  static const std::string jp2Sig("\x00\x00\x00\x0c\x6a\x50\x20\x20", 8);
  static const std::string j2kSig("\xff\x4f\xff\x51", 4);
  size_t pos = rawData.find(jp2Sig);
  if (pos == std::string::npos) pos = rawData.find(j2kSig);
  if (pos != std::string::npos && pos > 0) {
    RawImage retry = decodeJpxDataAt(rawData.substr(pos), alphaOut, indices);
    if (retry.ok) return retry;
  }
  return out;
}

namespace {
uint32_t be32(const unsigned char* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

struct Jp2Colr {
  int meth;
  int approx;
  long long enumCs;
};

struct Jp2Header {
  std::vector<Jp2Colr> colr;
  int nc = 0;
  int bpc = -1;
  bool bpcc = false;
  bool bpccEqual = true;
  int bpccVal = -1;
};

bool scanJp2Boxes(const unsigned char* d, size_t n, Jp2Header& h, int depth) {
  if (depth > kMaxJp2BoxNest) return false;
  size_t i = 0;
  bool sawIhdr = false;
  while (i + 8 <= n) {
    uint64_t len = be32(d + i);
    std::string type(reinterpret_cast<const char*>(d + i + 4), 4);
    size_t hdr = 8;
    if (len == 1) {
      if (i + 16 > n) return false;
      len = (static_cast<uint64_t>(be32(d + i + 8)) << 32) | be32(d + i + 12);
      hdr = 16;
    } else if (len == 0) {
      len = n - i;
    }
    if (len < hdr || len > n - i) return false;
    const unsigned char* p = d + i + hdr;
    size_t plen = static_cast<size_t>(len - hdr);
    if (type == "jp2h") {
      if (!scanJp2Boxes(p, plen, h, depth + 1)) return false;
      sawIhdr = true;
    } else if (type == "ihdr" && plen >= 10) {
      h.nc = (p[8] << 8) | p[9];
      h.bpc = plen >= 11 ? p[10] : 0;
      sawIhdr = true;
    } else if (type == "bpcc") {
      h.bpcc = true;
      for (size_t j = 1; j < plen; ++j) {
        if (p[j] != p[0]) h.bpccEqual = false;
      }
      if (plen > 0) h.bpccVal = p[0];
    } else if (type == "colr" && plen >= 3) {
      h.colr.push_back({p[0], p[2], p[0] == 1 && plen >= 7 ? static_cast<long long>(be32(p + 3)) : -1});
    }
    i += static_cast<size_t>(len);
  }
  return depth > 0 ? true : sawIhdr;
}
}

bool jpxPdfaConformant(const std::string& data, bool hasColorSpace, bool archive, bool unsignedOnly) {
  const unsigned char* d = reinterpret_cast<const unsigned char*>(data.data());
  size_t n = data.size();
  if (n < 12) return false;
  if (d[0] == 0xFF && d[1] == 0x4F) return false;
  Jp2Header h;
  if (!scanJp2Boxes(d, n, h, 0)) return false;
  if (h.nc != 1 && h.nc != 3 && h.nc != 4 && (archive || h.nc != 2)) return false;
  if (archive) {
    if (h.bpcc || h.bpc < 0 || h.bpc >= 0x80 || h.bpc + 1 > 38) return false;
    if (hasColorSpace) return true;
    const Jp2Colr* used = nullptr;
    int approx = 0;
    for (const Jp2Colr& c : h.colr) {
      if (c.approx != 1) continue;
      if (!used) used = &c;
      ++approx;
    }
    if (h.colr.size() != 1 && approx != 1) return false;
    if (!used && h.colr.size() == 1) used = &h.colr.front();
    if (!used || used->meth < 1 || used->meth > 3) return false;
    return used->enumCs != 19;
  }
  if (h.bpc == 0xFF && (!h.bpccEqual || h.bpccVal < 0)) return false;
  int bpcVal = h.bpccVal >= 0 ? h.bpccVal : h.bpc;
  if (unsignedOnly && (bpcVal & 0x80)) return false;
  int depthBits = (bpcVal & 0x7F) + 1;
  if (depthBits < 1 || depthBits > 38) return false;
  if (h.colr.size() != 1) return false;
  const Jp2Colr& c = h.colr.front();
  if (c.meth == 1) return c.enumCs >= 12 && c.enumCs <= 43 && c.enumCs != 19;
  return c.meth == 2;
}

namespace {
RawImage decodeJpxDataAt(const std::string& original, std::string& alphaOut, bool indices) {
  const std::string data = withoutTlm(original);
  RawImage out;
  alphaOut.clear();
  if (data.size() < 12) {
    out.error = "jpx data too short";
    return out;
  }
  const unsigned char* bytes = reinterpret_cast<const unsigned char*>(data.data());
  OPJ_CODEC_FORMAT fmt = OPJ_CODEC_JP2;
  if (bytes[0] == 0xFF && bytes[1] == 0x4F) fmt = OPJ_CODEC_J2K;

  opj_codec_t* codec = opj_create_decompress(fmt);
  opj_dparameters_t params;
  opj_set_default_decoder_parameters(&params);
  if (indices) params.flags |= OPJ_DPARAMETERS_IGNORE_PCLR_CMAP_CDEF_FLAG;
  opj_setup_decoder(codec, &params);

  opj_stream_t* stream = opj_stream_create(data.size(), OPJ_TRUE);
  MemStream ms{bytes, data.size(), 0};
  opj_stream_set_user_data(stream, &ms, nullptr);
  opj_stream_set_user_data_length(stream, data.size());
  opj_stream_set_read_function(stream, memRead);
  opj_stream_set_skip_function(stream, memSkip);
  opj_stream_set_seek_function(stream, memSeek);

  opj_image_t* image = nullptr;
  if (!opj_read_header(stream, codec, &image) || !image) {
    opj_stream_destroy(stream);
    opj_destroy_codec(codec);
    out.error = "jpx header unreadable";
    return out;
  }
  if (!opj_decode(codec, stream, image) || !opj_end_decompress(codec, stream)) {
    opj_image_destroy(image);
    opj_stream_destroy(stream);
    opj_destroy_codec(codec);
    out.error = "jpx decode failed";
    return out;
  }
  opj_stream_destroy(stream);
  opj_destroy_codec(codec);

  unsigned ncomps = image->numcomps;
  int width = static_cast<int>(image->comps[0].w);
  int height = static_cast<int>(image->comps[0].h);
  if (ncomps == 0 || width <= 0 || height <= 0 ||
      static_cast<long long>(width) * height > kMaxImagePixels) {
    opj_image_destroy(image);
    out.error = "jpx unsupported geometry";
    return out;
  }

  int colorComps = static_cast<int>(ncomps);
  int alphaIdx = -1;
  for (unsigned c = 0; c < ncomps; ++c) {
    if (image->comps[c].alpha) alphaIdx = static_cast<int>(c);
  }
  if (alphaIdx < 0 && (ncomps == 2 || ncomps == 4)) {
    if (image->color_space == OPJ_CLRSPC_GRAY && ncomps == 2) alphaIdx = 1;
    if (image->color_space == OPJ_CLRSPC_SRGB && ncomps == 4) alphaIdx = 3;
  }
  if (alphaIdx >= 0) colorComps -= 1;
  if (colorComps != 1 && colorComps != 3 && colorComps != 4) {
    opj_image_destroy(image);
    out.error = "jpx unsupported component count";
    return out;
  }

  out.samples.resize(static_cast<size_t>(width) * height * colorComps);
  if (alphaIdx >= 0) alphaOut.resize(static_cast<size_t>(width) * height);

  int outC = 0;
  for (unsigned c = 0; c < ncomps; ++c) {
    opj_image_comp_t& comp = image->comps[c];
    int prec = comp.prec ? static_cast<int>(comp.prec) : 8;
    int shift = prec > 8 ? prec - 8 : 0;
    int scale = prec < 8 && !indices ? (255 / ((1 << prec) - 1)) : 1;
    int adjust = comp.sgnd ? 1 << (prec - 1) : 0;
    int dx = comp.dx ? static_cast<int>(comp.dx) : 1;
    int dy = comp.dy ? static_cast<int>(comp.dy) : 1;
    int cw = static_cast<int>(comp.w);
    size_t compSize = static_cast<size_t>(comp.w) * comp.h;
    if (!comp.data || compSize == 0) {
      opj_image_destroy(image);
      out.error = "jpx component has no data";
      return out;
    }
    bool isAlpha = static_cast<int>(c) == alphaIdx;
    for (int y = 0; y < height; ++y) {
      int sy = dy > 1 ? y / dy : y;
      for (int x = 0; x < width; ++x) {
        int sx = dx > 1 ? x / dx : x;
        size_t cidx = static_cast<size_t>(sy) * cw + sx;
        long v = (cidx < compSize ? comp.data[cidx] : 0) + adjust;
        v = (v >> shift) * scale;
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        size_t p = static_cast<size_t>(y) * width + x;
        if (isAlpha) {
          alphaOut[p] = static_cast<char>(v);
        } else {
          out.samples[p * colorComps + outC] = static_cast<char>(v);
        }
      }
    }
    if (!isAlpha) ++outC;
  }
  OPJ_COLOR_SPACE space = image->color_space;
  opj_image_destroy(image);

  if (colorComps == 3 && (space == OPJ_CLRSPC_SYCC || space == OPJ_CLRSPC_EYCC)) {
    for (size_t p = 0; p + 2 < out.samples.size(); p += 3) {
      double y = static_cast<unsigned char>(out.samples[p]);
      double cb = static_cast<unsigned char>(out.samples[p + 1]) - 128.0;
      double cr = static_cast<unsigned char>(out.samples[p + 2]) - 128.0;
      double rgb[3] = {y + 1.402 * cr, y - 0.344136 * cb - 0.714136 * cr, y + 1.772 * cb};
      for (int k = 0; k < 3; ++k) {
        long v = std::lround(rgb[k]);
        out.samples[p + k] = static_cast<char>(v < 0 ? 0 : (v > 255 ? 255 : v));
      }
    }
  }

  out.width = width;
  out.height = height;
  out.comps = colorComps;
  out.ok = true;
  return out;
}
}
}
