#pragma once

#include <functional>
#include <set>
#include <string>
#include <vector>

#include "ctx.hh"

namespace pdfa {
struct ColorValue {
  std::string family;
  std::vector<std::string> colorants;
  std::vector<double> values;
  QPDFObjectHandle space;
};
using ColorRemap = std::function<bool(const ColorValue& in, unsigned objectClass, ColorValue& out)>;

struct InkRule {
  std::string match;
  std::string to;
  ColorValue look;
};
int mapInks(Ctx& ctx, const std::vector<InkRule>& rules, std::set<std::string>& used, std::set<std::string>& failures);
struct RemapHow {
  bool iccImages = false;
  bool fromBlack = false;
  int follow = 0;
};
int remapContentColors(Ctx& ctx, const ColorRemap& fn, const RemapHow& how = RemapHow());
struct SpaceTarget {
  int n = 0;
  QPDFObjectHandle space;
  std::function<bool(const double*, double*)> conv;
  double lab[4] = {-100, 100, -100, 100};
  bool fromLab = false;
};
using SpaceRemake = std::function<bool(const ColorValue& space, int components, SpaceTarget& out)>;
int remakeSpaces(Ctx& ctx, const SpaceRemake& make, std::set<std::string>& failures);
bool colorValueToLab(const ColorValue& c, double lab[3]);
bool colorValueToProcess(const ColorValue& c, int n, std::vector<double>& out);
double deltaE2000(const double* a, const double* b);
void passColorConvert(Ctx& ctx);
QPDFObjectHandle sampledColorFunction(QPDF& pdf, int inputs, const std::vector<double>& domain, int outputs,
                                      const std::function<bool(const double*, double*)>& fn);
void prepareColorJob(Options& opt, std::vector<Issue>& notes);
bool resolveIccByName(const Options& opt, const std::string& name, std::string& bytes);
std::string iccDescription(const std::string& bytes);
std::string fileIntentProfile(Ctx& ctx, const std::string& model);
void namePrintProfile(Ctx& ctx, const std::string& profile);
std::string builtinIccProfile(int components);
int convertSpotRgbAlternates(Ctx& ctx);
}
