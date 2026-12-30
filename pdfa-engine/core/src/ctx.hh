#pragma once

#include <algorithm>

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjGen.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <memory>
#include <map>
#include <set>
#include <vector>
#include <string>

#include "einvoice.hh"
#include "pdfa/pdfa.hh"

namespace pdfa {
struct Ctx {
  QPDF& pdf;
  const Options& opt;
  Result& res;
  int part;
  char conf;
  Family fam;
  std::set<QPDFObjGen> identityCmaps{};
  std::set<QPDFObjGen> keepWholeForms{};
  std::map<QPDFObjGen, QPDFObjectHandle> blankType3{};
  std::map<std::string, QPDFObjectHandle> fittedPrograms{};
  bool flattenOverprint = false;
  struct Packing {
    std::string codec;
    int quality = 92;
  } flattenPacking{};
  int pictureSpace = 0;
  std::set<QPDFObjGen> redrawnPages{};
  std::set<QPDFObjGen> iccChecked{};
  std::map<QPDFObjGen, std::vector<std::vector<uint32_t>>> textRuns{};
  bool textRunsReady = false;
  InvoiceProfile inv{};
  int inlineImagesFixed = 0;
  int contentPuaFixed = 0;
  std::set<std::string> incompleteScans{};
  int currentPage = 0;
  std::vector<std::shared_ptr<QPDF>> foreignDocs{};
  std::vector<std::shared_ptr<std::string>> foreignBuffers{};
  std::map<std::string, std::set<int>> ruleHitPages{};
  const unsigned char* src = nullptr;
  size_t srcSize = 0;
  std::string currentFix{};
  std::vector<QPDFPageObjectHelper>* fixPages = nullptr;
  const std::vector<int>* fixPageNumbers = nullptr;
  std::string outVersion{};
  int objectStreams = -1;

  bool isA() const { return fam == Family::PDFA; }
  bool isX() const { return fam == Family::PDFX || fam == Family::PDFVT; }
  bool isE() const { return fam == Family::PDFE; }
  bool isVT() const { return fam == Family::PDFVT; }
  bool dualX() const { return opt.dualPrint && fam == Family::PDFA && (part == 2 || part == 4); }
  bool x1a() const { return opt.level == Level::X1A; }
  bool cmykIntentOnly() const {
    return opt.level == Level::X1A || opt.level == Level::VT1;
  }
  bool pdf20Print() const {
    return opt.level == Level::X6 || opt.level == Level::VT3 ||
           opt.level == Level::X6N || opt.level == Level::X6P;
  }
  bool externalIntent() const {
    return opt.level == Level::X4P || opt.level == Level::X5N ||
           opt.level == Level::X5PG || opt.level == Level::X6N ||
           opt.level == Level::X6P;
  }
  bool allowRefXObjects() const {
    return opt.level == Level::X5G || opt.level == Level::X5PG ||
           opt.level == Level::VT2;
  }
  bool ua2() const { return opt.ua && isA() && part == 4; }
  bool pdf14Target() const {
    return (isA() && part == 1) || opt.level == Level::X1A || opt.level == Level::X3;
  }
  bool transparencyBanned() const { return pdf14Target(); }
  bool needUnicode() const {
    return isA() && (conf == 'U' || conf == 'A' || part == 4 || opt.ua);
  }
  bool needTagging() const { return isA() && conf == 'A'; }
  std::string docLang() const { return opt.docLang.empty() ? "en" : opt.docLang; }
  bool allowEmbeddedFiles() const {
    return isA() && (part == 3 || conf == 'F' || conf == 'E');
  }
  bool allow3D() const { return conf == 'E' || isE(); }

  void issue(const std::string& code, const std::string& detail, bool fixed) {
    Issue i;
    i.code = code;
    i.detail = detail;
    i.fixed = fixed;
    i.severity = issueSeverity(code);
    i.source = currentFix;
    if (currentPage > 0) i.pages.push_back(currentPage);
    if (opt.trace) opt.trace("issue " + code + (currentPage > 0 ? " p" + std::to_string(currentPage) : "") + ": " + detail);
    res.issues.push_back(std::move(i));
  }

  void issueMerged(const std::string& code, const std::string& detail, bool fixed) {
    for (Issue& i : res.issues) {
      if (i.code != code || i.detail != detail || i.fixed != fixed) continue;
      if (currentPage > 0 && std::find(i.pages.begin(), i.pages.end(), currentPage) == i.pages.end())
        i.pages.push_back(currentPage);
      return;
    }
    issue(code, detail, fixed);
  }

  void scanIncomplete(const std::string& what) {
    if (incompleteScans.insert(what).second) {
      issue("SCAN_INCOMPLETE",
            "could not read " + what + "; findings below may be incomplete for that content",
            false);
    }
  }

  void fatal(const std::string& code, const std::string& detail) {
    if (opt.trace) opt.trace("fatal " + code + ": " + detail);
    res.errorCode = code;
    res.error = detail;
  }

  bool failed() const { return !res.errorCode.empty(); }
};

struct PageScope {
  Ctx& ctx;
  int previous;
  PageScope(Ctx& c, int page) : ctx(c), previous(c.currentPage) { ctx.currentPage = page; }
  ~PageScope() { ctx.currentPage = previous; }
  PageScope(const PageScope&) = delete;
  PageScope& operator=(const PageScope&) = delete;
};
}
