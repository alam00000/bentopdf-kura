#include "kura/raster.hh"

#include <memory>
#include <mutex>
#include <type_traits>

#include "public/fpdfview.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace kura {
namespace {
void ensureInit() {
  static std::once_flag once;
  std::call_once(once, [] { FPDF_InitLibrary(); });
}

struct Doc {
  std::string bytes;
  FPDF_DOCUMENT doc = nullptr;
  ~Doc() {
    if (doc) FPDF_CloseDocument(doc);
  }
};

constexpr long long kMostPixels = 50000000LL;
constexpr long long kBandPixels = 6000000;

bool drawRgb(FPDF_PAGE page, int fullW, int fullH, int x0, int y0, int w, int h, std::string& rgb) {
  std::unique_ptr<std::remove_pointer_t<FPDF_BITMAP>, void (*)(FPDF_BITMAP)> bmp(FPDFBitmap_Create(w, h, 0), FPDFBitmap_Destroy);
  if (!bmp) return false;
  FPDFBitmap_FillRect(bmp.get(), 0, 0, w, h, 0xFFFFFFFFul);
  FPDF_RenderPageBitmap(bmp.get(), page, -x0, -y0, fullW, fullH, 0, 0x800);
  const unsigned char* buf = static_cast<const unsigned char*>(FPDFBitmap_GetBuffer(bmp.get()));
  int stride = FPDFBitmap_GetStride(bmp.get());
  if (!buf || stride <= 0) return false;
  rgb.assign(static_cast<size_t>(w) * h * 3, '\0');
  for (int y = 0; y < h; ++y) {
    const unsigned char* row = buf + static_cast<size_t>(y) * stride;
    for (int x = 0; x < w; ++x) {
      size_t o = (static_cast<size_t>(y) * w + x) * 3;
      rgb[o] = static_cast<char>(row[x * 4 + 2]);
      rgb[o + 1] = static_cast<char>(row[x * 4 + 1]);
      rgb[o + 2] = static_cast<char>(row[x * 4]);
    }
  }
  return true;
}

bool renderPage(Doc& d, int pageIndex, double dpi, int& w, int& h, std::string& rgb) {
  std::unique_ptr<std::remove_pointer_t<FPDF_PAGE>, void (*)(FPDF_PAGE)> page(FPDF_LoadPage(d.doc, pageIndex), FPDF_ClosePage);
  if (!page) return false;
  w = static_cast<int>(FPDF_GetPageWidthF(page.get()) * dpi / 72.0 + 0.5);
  h = static_cast<int>(FPDF_GetPageHeightF(page.get()) * dpi / 72.0 + 0.5);
  if (w <= 0 || h <= 0 || static_cast<long long>(w) * h > kMostPixels) return false;
  return drawRgb(page.get(), w, h, 0, 0, w, h, rgb);
}

struct InkDraw {
  int version = 1;
  FPDF_BOOL overprint = 1, note_overprint = 0, fields = 0;
  unsigned int kinds = 0, colors = 0, not_colors = 0, any_colors = 0;
};

struct InkCalls {
  void* (*open)(FPDF_DOCUMENT, const void*, unsigned long, FPDF_BOOL) = nullptr;
  void (*close)(void*) = nullptr;
  int (*process)(void*) = nullptr;
  int (*scan)(void*, int) = nullptr;
  int (*spots)(void*) = nullptr;
  unsigned long (*name)(void*, int, char*, unsigned long) = nullptr;
  FPDF_BOOL (*look)(void*, int, float*, float*) = nullptr;
  void* (*draw)(void*, FPDF_PAGE, int, int, int, int, int, int, const FS_RECTF*, const InkDraw*) = nullptr;
  void (*closeSheet)(void*) = nullptr;
  int (*width)(void*) = nullptr;
  int (*height)(void*) = nullptr;
  const unsigned char* (*plate)(void*, int) = nullptr;
  bool all = false;
};

void* symbolOf(const char* name) {
#ifdef _WIN32
  HMODULE m = GetModuleHandleA("pdfium.dll");
  return m ? reinterpret_cast<void*>(GetProcAddress(m, name)) : nullptr;
#else
  return dlsym(RTLD_DEFAULT, name);
#endif
}

const InkCalls& inkCalls() {
  static const InkCalls calls = [] {
    InkCalls c;
    c.all = true;
    auto get = [&c](auto& fn, const char* name) {
      fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(symbolOf(name));
      c.all = c.all && fn;
    };
    get(c.open, "EPDFInk_Open");
    get(c.close, "EPDFInk_Close");
    get(c.process, "EPDFInk_CountProcess");
    get(c.scan, "EPDFInk_ScanPage");
    get(c.spots, "EPDFInk_CountSpots");
    get(c.name, "EPDFInk_GetSpotName");
    get(c.look, "EPDFInk_GetSpotColor");
    get(c.draw, "EPDFInk_DrawPage");
    get(c.closeSheet, "EPDFInk_CloseSheet");
    get(c.width, "EPDFInk_GetSheetWidth");
    get(c.height, "EPDFInk_GetSheetHeight");
    get(c.plate, "EPDFInk_GetPlate");
    return c;
  }();
  return calls;
}
}

Rasterizer makeRasterizer(const void* data, std::size_t size, const std::string& password) {
  if (!data || !size) return Rasterizer();
  ensureInit();
  auto d = std::make_shared<Doc>();
  d->bytes.assign(static_cast<const char*>(data), size);
  d->doc = FPDF_LoadMemDocument(d->bytes.data(), static_cast<int>(d->bytes.size()),
                                password.empty() ? nullptr : password.c_str());
  if (!d->doc) return Rasterizer();
  return [d](int pageIndex, double dpi, int& w, int& h, std::string& rgb) {
    return renderPage(*d, pageIndex, dpi, w, h, rgb);
  };
}

bool renderFirstPage(const std::string& pdf, double dpi, int& width, int& height, std::string& rgb) {
  Rasterizer r = makeRasterizer(pdf.data(), pdf.size(), "");
  return r && r(0, dpi, width, height, rgb);
}

PageDrawer openPageDrawer(const std::string& pdf, const std::string& press, bool inks) {
  const InkCalls& call = inkCalls();
  if (pdf.empty() || (inks && !call.all)) return PageDrawer();
  ensureInit();
  struct Open {
    Doc doc;
    FPDF_PAGE page = nullptr;
    void* inks = nullptr;
    ~Open() {
      if (page) FPDF_ClosePage(page);
      if (inks) inkCalls().close(inks);
    }
  };
  auto o = std::make_shared<Open>();
  o->doc.bytes = pdf;
  o->doc.doc = FPDF_LoadMemDocument(o->doc.bytes.data(), static_cast<int>(o->doc.bytes.size()), nullptr);
  if (!o->doc.doc) return PageDrawer();
  if (inks) {
    o->inks = call.open(o->doc.doc, press.empty() ? nullptr : press.data(), press.size(), 1);
    if (!o->inks || call.process(o->inks) != 4 || call.scan(o->inks, 0) < 0) return PageDrawer();
  }
  o->page = FPDF_LoadPage(o->doc.doc, 0);
  if (!o->page) return PageDrawer();
  auto band = [o](int fullW, int fullH, const std::array<int, 4>& part, std::string& rgb, std::vector<InkPlate>& plates) {
    const InkCalls& call = inkCalls();
    const int w = part[2] - part[0], h = part[3] - part[1];
    if (!o->inks) return drawRgb(o->page, fullW, fullH, part[0], part[1], w, h, rgb);
    InkDraw how;
    FS_RECTF clip{0, 0, static_cast<float>(w), static_cast<float>(h)};
    std::unique_ptr<void, void (*)(void*)> sheet(
        call.draw(o->inks, o->page, -part[0], -part[1], fullW, fullH, 0, 0x800, &clip, &how), call.closeSheet);
    if (!sheet || call.width(sheet.get()) != w || call.height(sheet.get()) != h) return false;
    const std::size_t size = static_cast<std::size_t>(w) * h;
    for (std::size_t i = 0; i < plates.size(); ++i) {
      std::string& data = std::get<2>(plates[i]);
      const unsigned char* bytes = call.plate(sheet.get(), static_cast<int>(i));
      if (bytes) data.append(bytes, bytes + size);
      else data.append(size, '\xff');
    }
    return true;
  };
  std::vector<InkPlate> inksOfPage;
  static const char* process[] = {"Cyan", "Magenta", "Yellow", "Black"};
  for (int i = 0, n = inks ? 4 + call.spots(o->inks) : 0; i < n; ++i) {
    InkPlate p;
    auto& [name, look, data] = p;
    if (i < 4) {
      name = process[i];
      look[i] = 1;
    } else {
      name.resize(std::max<std::size_t>(1, call.name(o->inks, i - 4, nullptr, 0)));
      call.name(o->inks, i - 4, name.data(), name.size());
      name.pop_back();
      call.look(o->inks, i - 4, nullptr, look.data());
    }
    inksOfPage.push_back(std::move(p));
  }
  return [o, band, inksOfPage](int fullW, int fullH, const std::array<int, 4>& part, std::string& rgb, std::vector<InkPlate>& plates) {
    rgb.clear();
    plates = inksOfPage;
    const int w = part[2] - part[0], h = part[3] - part[1];
    if (fullW <= 0 || fullH <= 0 || w <= 0 || h <= 0 || static_cast<long long>(w) * h > kMostPixels) return false;
    const int rows = std::max(1, static_cast<int>(kBandPixels / w));
    for (int y = part[1]; y < part[3]; y += rows) {
      std::string some;
      if (!band(fullW, fullH, {part[0], y, part[2], std::min(part[3], y + rows)}, rows >= h ? rgb : some, plates)) return false;
      rgb += some;
    }
    return true;
  };
}
}
