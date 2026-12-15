// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/tool.h"

#include <cmath>
#include <cstdio>
#include <optional>
#include <utility>

#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "miniswe/harness/pi/tools/bash_tool.h"
#include "miniswe/harness/pi/tools/file_tools.h"
#include "miniswe/harness/pi/tools/truncate.h"

namespace miniswe::pi {
namespace {

const char* TypeName(const base::Value& value) {
  switch (value.type()) {
    case base::Value::Type::NONE: return "null";
    case base::Value::Type::BOOLEAN: return "boolean";
    case base::Value::Type::INTEGER:
    case base::Value::Type::DOUBLE: return "number";
    case base::Value::Type::STRING: return "string";
    case base::Value::Type::DICT: return "object";
    case base::Value::Type::LIST: return "array";
    default: return "binary";
  }
}

std::string NumberText(const base::Value& value) {
  if (value.is_int()) return base::NumberToString(value.GetInt());
  char buffer[40];
  std::snprintf(buffer, sizeof(buffer), "%.17g", value.GetDouble());
  return buffer;
}

/// Checks |value| against the part of JSON Schema that the tools use (type, properties,
/// required, items), converting near misses in place.
void Check(base::Value& value, const base::DictValue& schema, const std::string& path,
           std::vector<std::string>& errors) {
  const std::string* type = schema.FindString("type");
  if (!type) return;
  if (*type == "string" && (value.is_int() || value.is_double())) {
    value = base::Value(NumberText(value));
  } else if (*type == "string" && value.is_bool()) {
    value = base::Value(value.GetBool() ? "true" : "false");
  } else if (*type == "number" && value.is_string()) {
    double number = 0;
    if (base::StringToDouble(base::TrimWhitespaceASCII(value.GetString(), base::TRIM_ALL),
                             &number) &&
        std::isfinite(number))
      value = base::Value(number);
  } else if (*type == "array" && !value.is_list() && !value.is_none()) {
    value = base::Value(base::ListValue().Append(std::move(value)));
  }
  if (*type != TypeName(value)) {
    errors.push_back("  - " + (path.empty() ? "root" : path) + ": expected " + *type + ", got " +
                     TypeName(value));
    return;
  }

  auto below = [&path](const std::string& name) { return path.empty() ? name : path + "." + name; };
  if (value.is_dict()) {
    base::DictValue& dict = value.GetDict();
    const base::DictValue* properties = schema.FindDict("properties");
    const base::ListValue* required = schema.FindList("required");
    if (!properties) return;
    for (const auto [name, property] : *properties) {
      const bool is_required = required && required->contains(name);
      base::Value* member = dict.Find(name);
      if (member && member->is_none() && !is_required) {
        dict.Remove(name);
      } else if (member) {
        Check(*member, property.GetDict(), below(name), errors);
      } else if (is_required) {
        errors.push_back("  - " + below(name) + ": missing");
      }
    }
  } else if (value.is_list()) {
    const base::DictValue* items = schema.FindDict("items");
    if (!items) return;
    size_t i = 0;
    for (base::Value& item : value.GetList())
      Check(item, *items, below(base::NumberToString(i++)), errors);
  }
}

}  // namespace

ToolResult ErrorResult(std::string text) {
  return {std::move(text), true};
}

base::expected<base::DictValue, std::string> CheckArguments(const Tool& tool,
                                                            std::string_view json) {
  base::Value arguments{base::DictValue()};
  if (!base::TrimWhitespaceASCII(json, base::TRIM_ALL).empty()) {
    auto parsed = base::JSONReader::ReadAndReturnValueWithError(json, base::JSON_PARSE_RFC);
    std::string error;
    if (!parsed.has_value()) error = parsed.error().ToString();
    else if (!parsed->is_dict()) error = "Tool arguments must be a JSON object";
    if (!error.empty()) {
      return base::unexpected("Invalid arguments for tool \"" + tool.name() + "\": " + error +
                              "\n\nReceived arguments:\n" + ToValidUtf8(json));
    }
    arguments = std::move(*parsed);
  }
  const base::DictValue received = arguments.GetDict().Clone();
  tool.PrepareArguments(arguments.GetDict());
  std::vector<std::string> errors;
  Check(arguments, tool.definition().parameters, "", errors);
  if (errors.empty()) return base::ok(std::move(arguments).TakeDict());
  return base::unexpected(
      "Validation failed for tool \"" + tool.name() + "\":\n" + base::JoinString(errors, "\n") +
      "\n\nReceived arguments:\n" +
      base::WriteJsonWithOptions(received, base::JSONWriter::OPTIONS_PRETTY_PRINT).value_or(""));
}

std::vector<std::unique_ptr<Tool>> CreateCodingTools(environment::Environment* environment,
                                                     const environment::CommandRequest& command,
                                                     const std::string& home) {
  const base::FilePath& cwd = *command.working_directory;
  const auto runner = CreateFileChangeRunner();
  std::vector<std::unique_ptr<Tool>> tools;
  tools.push_back(CreateReadTool(cwd, home));
  tools.push_back(CreateBashTool(environment, command));
  tools.push_back(CreateEditTool(cwd, home, runner));
  tools.push_back(CreateWriteTool(cwd, home, runner));
  return tools;
}

}  // namespace miniswe::pi
