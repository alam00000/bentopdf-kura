#include <cmath>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "pdfa/pdfa.hh"
#include "profile_types.hh"
#include "profile_vars.hh"

namespace pdfa {
namespace {
std::string quoted(const std::string& s) {
  Json j;
  j.type = Json::kStr;
  j.str = s;
  return jsonText(j);
}

std::string number(double v) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.6g", std::isfinite(v) ? v : 0.0);
  return buf;
}

std::string pageList(const std::vector<int>& pages) {
  std::string o = "[";
  for (size_t i = 0; i < pages.size(); ++i) o += (i ? "," : "") + std::to_string(pages[i]);
  return o + "]";
}

std::string placeText(const Place& p) {
  std::string o = "{\"page\":" + std::to_string(p.page);
  if (p.hasBox) o += ",\"box\":[" + number(p.x0) + "," + number(p.y0) + "," + number(p.x1) + "," + number(p.y1) + "]";
  if (!p.facts.empty()) o += ",\"object\":" + p.facts;
  return o + "}";
}

std::string issueText(const Issue& i) {
  std::string o = "{\"code\":" + quoted(i.code) + ",\"severity\":" + std::to_string(i.severity) +
                  ",\"done\":" + (i.fixed ? "true" : "false") + ",\"detail\":" + quoted(i.detail) +
                  ",\"source\":" + quoted(i.source) + ",\"about\":" + quoted(i.about) +
                  ",\"count\":" + std::to_string(i.count) + ",\"pages\":" + pageList(i.pages) + ",\"places\":[";
  for (size_t k = 0; k < i.places.size(); ++k) o += (k ? "," : "") + placeText(i.places[k]);
  return o + "]}";
}

std::string issueList(const std::vector<Issue>& list) {
  std::string o = "[";
  for (size_t k = 0; k < list.size(); ++k) o += (k ? "," : "") + issueText(list[k]);
  return o + "]";
}
}

std::string reportJson(const Result& r) {
  return std::string("{\"engine\":") + quoted(kEngineVersion) + ",\"ok\":" + (r.ok ? "true" : "false") +
         ",\"compliant\":" + (r.compliant ? "true" : "false") + ",\"level\":" + quoted(r.level) +
         ",\"error\":" + quoted(r.error) + ",\"errorCode\":" + quoted(r.errorCode) +
         ",\"suggested\":" + quoted(r.suggestedLevel) + ",\"analysis\":" + issueList(r.analysis) +
         ",\"issues\":" + issueList(r.issues) +
         (r.inventory.empty() ? std::string() : ",\"inventory\":" + r.inventory) + "}";
}
}
