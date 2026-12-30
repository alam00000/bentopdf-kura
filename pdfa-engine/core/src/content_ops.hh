#pragma once

#include <qpdf/QPDFObjectHandle.hh>

#include <string>
#include <utility>
#include <vector>

#include "profile_events.hh"
#include "util.hh"

namespace pdfa {
struct ContentOp {
  size_t start = 0, end = 0, at = 0;
  std::string op, name;
  std::vector<double> n;
};

class ContentOps : public QPDFObjectHandle::ParserCallbacks {
 public:
  std::vector<ContentOp> ops;
  void handleObject(QPDFObjectHandle obj, size_t off, size_t len) override {
    if (o_.end == 0) o_.start = off;
    o_.end = off + len;
    if (obj.isNumber()) o_.n.push_back(obj.getNumericValue());
    if (obj.isName()) o_.name = obj.getName();
    if (!obj.isOperator()) return;
    o_.op = obj.getOperatorValue();
    o_.at = off;
    ops.push_back(std::move(o_));
    o_ = ContentOp();
  }
  void handleEOF() override {}

 private:
  ContentOp o_;
};

inline Mat matrixOf(QPDFObjectHandle m) {
  Mat r;
  if (!m.isArray() || m.getArrayNItems() != 6) return r;
  double v[6];
  for (int i = 0; i < 6; ++i) v[i] = numOf(m.getArrayItem(i), i == 0 || i == 3 ? 1 : 0);
  r.a = v[0]; r.b = v[1]; r.c = v[2]; r.d = v[3]; r.e = v[4]; r.f = v[5];
  return r;
}
}
