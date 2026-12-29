#pragma once

#include <qpdf/QPDFPageObjectHelper.hh>

#include <map>
#include <set>

#include "ctx.hh"

namespace pdfa {
bool actionAllowed(Ctx& ctx, QPDFObjectHandle action);
bool sameValue(QPDFObjectHandle a, QPDFObjectHandle b, int depth = 0);
void setAsideNonPrinting(Ctx& ctx);
bool nextChainAllowed(Ctx& ctx, QPDFObjectHandle action, int depth);
bool rasterFlattenPage(Ctx& ctx, QPDFPageObjectHelper& ph, int pageIndex,
                       bool preserveText = false, double dpi = 0);
void completeResources(Ctx& ctx);
std::string invisibleTextLayer(QPDFPageObjectHelper& ph, int& runs);
QPDFObjectHandle buildIccStream(Ctx& ctx, const unsigned char* data, unsigned int len, int n);
bool aaForbidden(Ctx& ctx, QPDFObjectHandle aa, const std::string& where);
void sanitizeAdditionalActions(Ctx& ctx, QPDFObjectHandle dict, const std::string& where,
                               bool aaAllowed);

void passAnalyze(Ctx& ctx);
void passOutlineFonts(Ctx& ctx);
int outlineAllText(Ctx& ctx, std::vector<QPDFPageObjectHelper>& pages, std::set<std::string>& left);
void passProfile(Ctx& ctx, const unsigned char* inputData, std::size_t inputSize);
void applyProfileFixes(Options& opt, std::vector<Issue>& notes);
void passProfileFixups(Ctx& ctx);
bool isContentFix(const std::string& id);
void passStructure(Ctx& ctx);
void passPages(Ctx& ctx);
void passImageResolution(Ctx& ctx);
void passCompleteResources(Ctx& ctx);
void passColor(Ctx& ctx);
void passDowngradeIcc(Ctx& ctx);
void passPrint(Ctx& ctx);
void dropMismatchedTrapNets(Ctx& ctx);
void passFonts(Ctx& ctx);
void passGlyphClean(Ctx& ctx);
void passMetadata(Ctx& ctx);
void passLimits(Ctx& ctx);
double type3ProcWidth(QPDFObjectHandle glyph);
void completeImageData(Ctx& ctx, QPDFObjectHandle image);
void checkFileSyntax(Ctx& ctx, const unsigned char* data, std::size_t size, bool encrypted);
void passTagging(Ctx& ctx);
void repairStructure(Ctx& ctx, const std::vector<std::string>& what, std::vector<std::string>& done);
void repairFonts(Ctx& ctx, const std::vector<std::string>& what, std::vector<std::string>& done, std::vector<std::string>& left);
int cleanMissingGlyphs(Ctx& ctx, bool onlyEmpty);
int dropAnnots(Ctx& ctx, std::vector<QPDFPageObjectHelper>& pages, const std::function<bool(QPDFObjectHandle)>& gone);
void drawOver(Ctx& ctx, QPDFPageObjectHelper& ph, const std::string& content);
bool drawAnnotLook(Ctx& ctx, QPDFObjectHandle annot);
std::set<QPDFObjGen> hiddenLayers(Ctx& ctx);
void stripSignatures(Ctx& ctx, QPDFObjectHandle root);
std::vector<QPDFObjectHandle> allFilespecs(QPDF& pdf, QPDFObjectHandle tree);
void handleOptionalContent(Ctx& ctx, QPDFObjectHandle root);
void passSemanticRepair(Ctx& ctx, bool mergeHeadings = true);
void passBookmarks(Ctx& ctx);
bool pageHasTransparency(Ctx& ctx, QPDFPageObjectHelper& ph);
void flattenOptionalContent(Ctx& ctx, std::vector<QPDFPageObjectHelper>& pages, bool keepHidden,
                            long long& droppedMarks, long long& droppedObjects);
bool vectorFlattenPage(Ctx& ctx, QPDFPageObjectHelper& ph, int pageIndex, int* regionsOut = nullptr,
                       double dpi = 0);
bool resourcesHaveTransparency(QPDFObjectHandle res);
bool resourcesOverprint(QPDFObjectHandle res, std::set<QPDFObjGen>& seen, int depth = 0);
bool resourcesHaveTransparency(QPDFObjectHandle res, std::map<QPDFObjGen, bool>& memo, int depth = 0);
void neutraliseTransparency(Ctx& ctx, QPDFObjectHandle res);
bool simpleFontAdvances(QPDFObjectHandle font, std::vector<double>& w);
Result convertOnce(const unsigned char* data, std::size_t size, const Options& options);
}
