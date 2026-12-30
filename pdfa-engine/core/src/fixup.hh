#pragma once

#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageObjectHelper.hh>

#include <functional>
#include <set>
#include <string>
#include <vector>

#include "check_registry.hh"
#include "colorconv.hh"
#include "ctx.hh"
#include "profile_types.hh"

namespace pdfa {
struct FixupCtx {
  Ctx& ctx;
  std::vector<QPDFPageObjectHelper>& pages;
  const PfFix& fix;
  std::vector<int> pageIdx{};
  int pageCount = 0;
  int indexOf(size_t k) const { return k < pageIdx.size() ? pageIdx[k] : static_cast<int>(k); }
  const std::string& str(const char* name) const { return fixParam(fix, name); }
  double num(const char* name) const { return fixParamNum(fix, name); }
  bool flag(const char* name) const { return fixParamBool(fix, name); }
  bool has(const char* name) const { return !fixParam(fix, name).empty(); }
  void note(const std::string& what) const { ctx.issue("FIX_DONE", fix.id + ": " + what, true); }
  void fail(const std::string& what) const { ctx.issue("FIX_NOT_NEEDED", fix.id + ": " + what, false); }
};

using FixFn = bool (*)(const FixupCtx&);
bool fixThinLines(const FixupCtx& f);
bool fixColorConvert(const FixupCtx& f);
void readColorJob(const Options& opt, const PfFix& f, ColorJob& job);
bool fixPageAddMarks(const FixupCtx& f);
FixFn findMoreFix(const std::string& id);
FixFn findImageFix(const std::string& id);

std::string boxKey(const std::string& v);
bool parseColorText(const std::string& text, ColorValue& out);
bool readBox(QPDFObjectHandle b, double r[4]);
QPDFObjectHandle newBox(double a, double b, double c, double d);
QPDFObjectHandle familySpace(const ColorValue& c);
QPDFObjectHandle separationSpace(Ctx& ctx, const std::string& name, const ColorValue& look);
std::string fillOp(const ColorValue& c, bool stroke);
std::string xmlEscape(const std::string& s);
std::string pdfNow(Ctx& ctx);
bool regexLikeMatch(const std::string& pattern, const std::string& value);
std::vector<QPDFObjectHandle> matchingLayers(Ctx& ctx, const std::string& pattern);
void setMembership(QPDFObjectHandle d, const std::string& key, QPDFObjectHandle g, bool present);
bool reencodeImage(QPDFObjectHandle img, const std::string& px, int w, int h, int comps, bool lossy, int quality = 90);
std::string lastFilter(QPDFObjectHandle d);
QPDFObjectHandle findOrAddLayer(Ctx& ctx, const std::string& label, const std::string& procStep);
std::vector<std::string> ruleIdsFor(Ctx& ctx, const std::string& checkName);
QPDFObjectHandle formOf(Ctx& ctx, const std::string& body, double w, double h, QPDFObjectHandle res);
int placeStamp(const FixupCtx& f, const std::function<QPDFObjectHandle(int, double&, double&)>& make, const std::string& resName, double scale, bool asSeen = false);
std::string fmtCm(double a, double b, double c, double d, double e, double f);
void transformPageContent(Ctx& ctx, QPDFPageObjectHelper& ph, double a, double d, double e, double f);
void scaleBox(QPDFObjectHandle page, const std::string& key, double a, double d, double e, double f);
void transformAnnots(QPDFObjectHandle page, double a, double d, double e, double f);
int placeFormOnPages(Ctx& ctx, std::vector<QPDFPageObjectHelper>& pages, QPDFObjectHandle form, double w, double h, double x, double y, const std::string& anchor, const std::string& box, double scale, double rot, bool behind, const std::string& resName, QPDFObjectHandle ocg = QPDFObjectHandle());
std::vector<QPDFObjectHandle> scopeObjects(Ctx& ctx);
std::vector<QPDFObjectHandle> graphicsStates(Ctx& ctx);
int scrubExtGStates(Ctx& ctx, const std::set<std::string>& keys);
std::string regexEscaped(const std::string& s);
QPDFObjectHandle boxOnPage(QPDFPageObjectHelper& ph, const std::string& name);
void addAutoState(Ctx& ctx, const std::string& event, const std::string& category, QPDFObjectHandle g);
QPDFObjectHandle usageDict(QPDFObjectHandle g, const std::string& category);
std::string readFileText(const std::string& path);
std::string resolvePath(const FixupCtx& f, const std::string& path);
std::vector<QPDFObjectHandle> colorantArrays(QPDF& pdf);
QPDFObjectHandle outlineItem(Ctx& ctx, const std::string& title, QPDFObjectHandle page, double x, double y);
bool renderedContentBox(Ctx& ctx, QPDFPageObjectHelper& ph, int pageIndex, double dpi, double out[4]);
void keepTrim(QPDFPageObjectHelper& ph, const std::string& target, const double to[4]);
int quarterTurns(QPDFPageObjectHelper& ph);
void walkStruct(QPDFObjectHandle node, std::set<QPDFObjGen>& seen, int depth, const std::function<void(QPDFObjectHandle)>& fn);
bool hasContentKids(QPDFObjectHandle e);
struct LibColor {
  std::string name;
  double lab[3];
  ColorValue look;
};
std::vector<LibColor> loadColorLibrary(const std::string& path);
std::string plainSpotName(const std::string& name);
bool fixPlaceColourBar(const FixupCtx& f);
bool fixPlaceInkNames(const FixupCtx& f);
FixFn findPressFix(const std::string& id);
int setRenderingIntent(const FixupCtx& f, const std::vector<QPDFObjectHandle>& states, const std::string& intent, bool onlyUnknown);
}
