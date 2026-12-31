// ----------------------------------------------------------------------------
// yaml_schema.cpp — Private yaml-cpp bridge and ve::schema::YamlS format
// ----------------------------------------------------------------------------
#include "ve/ros/schema.h"
#include "ve/core/data.h"

#include <yaml-cpp/yaml.h>

#include <cctype>
#include <cerrno>
#include <cstdlib>

namespace ve {

namespace {

bool parseInt64(const std::string& raw, std::int64_t& out)
{
    if (raw.empty()) return false;

    if (raw.size() > 2 && raw[0] == '0' && (raw[1] == 'x' || raw[1] == 'X')) {
        std::int64_t value = 0;
        const char* begin = raw.data() + 2;
        const char* end = raw.data() + raw.size();
        auto [ptr, ec] = std::from_chars(begin, end, value, 16);
        if (ec == std::errc{} && ptr == end) {
            out = value;
            return true;
        }
        return false;
    }

    const char* begin = raw.data();
    const char* end = raw.data() + raw.size();
    if (raw[0] == '+') {
        if (raw.size() < 2 || !std::isdigit(static_cast<unsigned char>(raw[1]))) return false;
        ++begin;
    }

    std::int64_t value = 0;
    auto [ptr, ec] = std::from_chars(begin, end, value, 10);
    if (ec == std::errc{} && ptr == end) {
        out = value;
        return true;
    }
    return false;
}

bool isYamlFloatLiteral(const std::string& raw)
{
    if (raw.empty()) return false;
    std::size_t i = (raw[0] == '+' || raw[0] == '-') ? 1 : 0;
    if (i >= raw.size()) return false;

    bool has_int_digits = false;
    while (i < raw.size() && std::isdigit(static_cast<unsigned char>(raw[i]))) {
        has_int_digits = true;
        ++i;
    }

    bool has_dot = false;
    bool has_frac_digits = false;
    if (i < raw.size() && raw[i] == '.') {
        has_dot = true;
        ++i;
        while (i < raw.size() && std::isdigit(static_cast<unsigned char>(raw[i]))) {
            has_frac_digits = true;
            ++i;
        }
    }

    if (!has_int_digits && !has_frac_digits) return false;

    bool has_exp = false;
    if (i < raw.size() && (raw[i] == 'e' || raw[i] == 'E')) {
        has_exp = true;
        ++i;
        if (i < raw.size() && (raw[i] == '+' || raw[i] == '-')) ++i;
        bool has_exp_digits = false;
        while (i < raw.size() && std::isdigit(static_cast<unsigned char>(raw[i]))) {
            has_exp_digits = true;
            ++i;
        }
        if (!has_exp_digits) return false;
    }

    return i == raw.size() && (has_dot || has_exp);
}

bool parseDouble(const std::string& raw, double& out)
{
    if (!isYamlFloatLiteral(raw)) return false;
    errno = 0;
    char* end = nullptr;
    const double value = std::strtod(raw.c_str(), &end);
    if (errno == ERANGE || end != raw.c_str() + raw.size()) return false;
    out = value;
    return true;
}

bool isNullLiteral(const std::string& raw)
{
    return raw == "~" || raw == "null" || raw == "Null" || raw == "NULL";
}

bool isTrueLiteral(const std::string& raw)
{
    return raw == "true" || raw == "True" || raw == "TRUE";
}

bool isFalseLiteral(const std::string& raw)
{
    return raw == "false" || raw == "False" || raw == "FALSE";
}

bool needsQuoting(const std::string& raw)
{
    if (raw.empty() || isNullLiteral(raw) || isTrueLiteral(raw) || isFalseLiteral(raw)) return true;
    std::int64_t int_val = 0;
    if (parseInt64(raw, int_val)) return true;
    double dbl_val = 0.0;
    return parseDouble(raw, dbl_val);
}

void emitString(YAML::Emitter& out, const std::string& value)
{
    if (needsQuoting(value)) {
        out << YAML::DoubleQuoted << value;
    } else {
        out << value;
    }
}

void emitVar(YAML::Emitter& out, const Var& value)
{
    switch (value.type()) {
        case Var::NONE:
            out << YAML::Null;
            break;
        case Var::BOOL:
            out << value.toBool();
            break;
        case Var::INT:
            out << value.toInt64();
            break;
        case Var::DOUBLE:
            out << value.toDouble();
            break;
        case Var::STRING:
            emitString(out, value.toString());
            break;
        case Var::BIN: {
            const Bytes bytes = value.toBin();
            emitString(out, std::string(bytes.begin(), bytes.end()));
            break;
        }
        case Var::LIST: {
            const auto& list = value.toList();
            if (list.empty()) {
                out << YAML::Flow << YAML::BeginSeq << YAML::EndSeq;
            } else {
                out << YAML::BeginSeq;
                for (const auto& item : list) emitVar(out, item);
                out << YAML::EndSeq;
            }
            break;
        }
        case Var::DICT: {
            const auto& dict = value.toDict();
            if (dict.empty()) {
                out << YAML::Flow << YAML::BeginMap << YAML::EndMap;
            } else {
                out << YAML::BeginMap;
                for (const auto& [key, item] : dict) {
                    out << YAML::Key;
                    emitString(out, key);
                    out << YAML::Value;
                    emitVar(out, item);
                }
                out << YAML::EndMap;
            }
            break;
        }
        default:
            emitString(out, value.toString());
            break;
    }
}

std::string emitYamlImpl(const Var& value, const schema::YamlS::ExportOptions& options)
{
    YAML::Emitter emitter;
    emitter.SetIndent(options.indent > 0 ? options.indent : 2);
    if (options.flow) {
        emitter.SetMapFormat(YAML::Flow);
        emitter.SetSeqFormat(YAML::Flow);
    }
    emitVar(emitter, value);
    return emitter.c_str() ? std::string(emitter.c_str()) : std::string();
}

Var yamlNodeToVar(const YAML::Node& node)
{
    if (!node.IsDefined() || node.IsNull()) return Var();

    if (node.IsScalar()) {
        const std::string& raw = node.Scalar();
        const std::string& tag = node.Tag();

        if (tag == "!" || tag == "tag:yaml.org,2002:str" || tag == "!!str") {
            return Var(raw);
        }
        if (tag == "tag:yaml.org,2002:null" || tag == "!!null") {
            return Var();
        }
        if (tag == "tag:yaml.org,2002:bool" || tag == "!!bool") {
            return Var(node.as<bool>());
        }
        if (tag == "tag:yaml.org,2002:int" || tag == "!!int") {
            return Var(node.as<std::int64_t>());
        }
        if (tag == "tag:yaml.org,2002:float" || tag == "!!float") {
            return Var(node.as<double>());
        }

        if (isNullLiteral(raw)) return Var();
        if (isTrueLiteral(raw)) return Var(true);
        if (isFalseLiteral(raw)) return Var(false);

        std::int64_t int_val = 0;
        if (parseInt64(raw, int_val)) return Var(int_val);

        double dbl_val = 0.0;
        if (parseDouble(raw, dbl_val)) return Var(dbl_val);

        return Var(raw);
    }

    if (node.IsSequence()) {
        Var::ListV list;
        list.reserve(node.size());
        for (const auto& item : node) {
            list.push_back(yamlNodeToVar(item));
        }
        return Var(std::move(list));
    }

    if (node.IsMap()) {
        Var::DictV dict;
        for (const auto& kv : node) {
            const std::string key = kv.first.IsScalar() ? kv.first.Scalar() : kv.first.as<std::string>();
            dict[key] = yamlNodeToVar(kv.second);
        }
        return Var(std::move(dict));
    }

    return Var();
}

struct YamlFormatRegistrar
{
    YamlFormatRegistrar()
    {
        schema::registerSchemaFormat("yaml", {
            [](const Data* d, const Data* opts) {
                return schema::YamlS::fromData(d, schema::YamlS::ExportOptions::fromData(opts));
            },
            [](Data* d, const std::string& data) {
                return schema::YamlS::toData(d, data);
            },
            [](const Asset* a, const Data* opts) {
                return schema::YamlS::fromAsset(a, schema::YamlS::ExportOptions::fromData(opts));
            },
            [](const std::string& data) {
                return schema::YamlS::toAsset(data);
            }
        });
    }
};

YamlFormatRegistrar s_yaml_format_registrar;

} // namespace

namespace ros::yaml {

std::string encode(const Var& v)
{
    return emitYamlImpl(v, schema::YamlS::ExportOptions{});
}

std::string encode(const Data* d)
{
    return schema::YamlS::fromData(d);
}

bool decode(const std::string& yaml_str, Var& out, std::string& error)
{
    error.clear();
    out = Var();
    try {
        const YAML::Node root = YAML::Load(yaml_str);
        out = yamlNodeToVar(root);
        return true;
    } catch (const YAML::Exception& e) {
        error = e.what();
        return false;
    }
}

Var decode(const std::string& yaml_str)
{
    Var out;
    std::string error;
    decode(yaml_str, out, error);
    return out;
}

} // namespace ros::yaml

namespace schema {

YamlS::ExportOptions YamlS::ExportOptions::fromData(const Data* opts)
{
    ExportOptions out;
    if (!opts) return out;
    out.indent = opts->get("indent").toInt(out.indent);
    out.flow   = opts->get("flow").toBool(out.flow);
    return out;
}

Asset::Pack YamlS::toAsset(const std::string& data, bool with_checksum, bool auto_ignore)
{
    Var value;
    std::string error;
    if (!ros::yaml::decode(data, value, error)) return {};
    return VarS::toAsset(value, with_checksum, auto_ignore);
}

std::string YamlS::fromData(const Data* d, int indent)
{
    return fromNode(d, indent);
}

std::string YamlS::fromData(const Data* d, const ExportOptions& options)
{
    return fromNode(d, options);
}

bool YamlS::toData(Data* d, const std::string& data)
{
    return toData(d, data, Data::COPY_DEFAULT);
}

bool YamlS::toData(Data* d, const std::string& data, int copy_flags)
{
    if (!d) return false;
    Var value;
    std::string error;
    if (!ros::yaml::decode(data, value, error)) return false;
    return VarS::toData(d, value, copy_flags);
}

std::string YamlS::emitYaml(const Var& value, const ExportOptions& options)
{
    return emitYamlImpl(value, options);
}

} // namespace schema

} // namespace ve
