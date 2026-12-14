// JSON form of gs::api value types (contract C7, tests/fixtures/api/README.md).
// Field names are the C1 field names; enums are lowercase strings without the k prefix ("decision",
// "flop", "kOk" -> "ok"); vectors are arrays; floats are printed with 7 significant digits. Swift decodes
// these in SuiteCoreTesting (FixtureCodec). E5 extends the dumper to the real engine.
#pragma once

#include <string>

#include "gpusolver/api/engine.hpp"

namespace gs::api::json {

std::string to_json(const Status& s);
std::string to_json(const NodeHeader& h);
std::string to_json(const NodeView& v);
std::string to_json(const NavResult& r);
std::string to_json(const LineResult& r);
std::string to_json(const ChanceView& c);
std::string to_json(const Progress& p);
std::string to_json(const EngineInfo& e);
// v0.2 (W1)
std::string to_json(const RunoutReport& r);
std::string to_json(const TreeOutline& t);
std::string to_json(const CategoryDefs& d);
// PL6w / PL6x
std::string to_json(const HandTablePage& p);
std::string to_json(const Capabilities& c);

}  // namespace gs::api::json
