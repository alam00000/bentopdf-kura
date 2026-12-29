#pragma once

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>

#include <map>
#include <string>
#include <vector>

#include "ctx.hh"

namespace pdfa {
class XmpPacket {
 public:
  explicit XmpPacket(QPDFObjectHandle stream);
  explicit XmpPacket(const std::string& text) : text_(text) { parse(); }
  bool ok() const { return ok_; }
  const std::string& text() const { return text_; }
  std::string value(const std::string& ns, const std::string& name) const;
  bool remove(const std::string& ns, const std::string& name);
  void set(const std::string& ns, const std::string& prefix, const std::string& name, const std::string& value);
  void store();

 private:
  struct Attr {
    std::string ns, name, value;
    size_t from = 0, to = 0;
  };
  struct Item {
    std::string ns, name, prefix;
    size_t from = 0, inner = 0, innerEnd = 0, to = 0;
    int parent = -1;
    std::vector<Attr> attrs;
  };
  void parse();
  bool isDescription(int i) const;
  QPDFObjectHandle stream_;
  std::string text_;
  std::vector<Item> items_;
  bool ok_ = false;
};

bool pdfDateToIso(const std::string& raw, std::string& iso);
void setXmpProperty(QPDF& pdf, const std::string& ns, const std::string& prefix, const std::string& name, const std::string& value);
void infoToXmp(QPDF& pdf, const std::string& key, const std::string& value);
int rebuildMetadata(Ctx& ctx, const std::string& rules, bool onlyIfInvalid, std::string& why);
}
