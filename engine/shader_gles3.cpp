// SPDX-License-Identifier: GPL-3.0-or-later
// D3D11 -> GLES3x platform for Shader objects: see shader_gles3.h. Record layouts in docs/STATUS.md
// (M4a); the parameter record follows USCSandbox (GPL-3.0, Processor/ShaderParams.cs and friends).
#include "engine/shader_gles3.h"

#include <algorithm>
#include <cstring>
#include <map>

#include "engine/shader_xlat.h"
#include "engine/unity_file.h"

namespace UnityBridge::ShaderGles3 {
namespace {

using TypeTree::Value;

constexpr uint32_t kD3D11 = 4, kGles3x = 9;
constexpr int kTypeGles3 = 4;  // kShaderGpuProgramGLES3
constexpr int32_t kRecordVersion = 202012090;
constexpr int kShaderClass = 48, kBuildSettingsClass = 141, kTexture2DClass = 28;
const char* const kStages[] = {"progVertex", "progFragment", "progGeometry", "progHull", "progDomain",
                               "progRayTracing"};

// The platform blob a subprogram's m_BlobIndex refers to, by its GPU program type
// (UnityPy's ShaderGpuProgramType): a pass's groups list every platform's subprograms in turn.
uint32_t PlatformOf(int64_t gpuType) {
  if (gpuType >= 2 && gpuType <= 4) return kGles3x;  // GLES31AEP, GLES31, GLES3
  if (gpuType >= 13 && gpuType <= 22) return kD3D11;  // DX10Level9 and DX11
  return 0;
}

// --- records ----------------------------------------------------------------------------------

class In {
public:
  In(const uint8_t* p, size_t n) : p_(p), n_(n) {}
  bool ok = true;
  int32_t I32() {
    int32_t v = 0;
    if (pos_ + 4 > n_) { ok = false; return 0; }
    std::memcpy(&v, p_ + pos_, 4);
    pos_ += 4;
    return v;
  }
  std::string Bytes() {
    const int32_t n = I32();
    if (n < 0 || size_t(n) > n_ - pos_) { ok = false; return {}; }
    std::string s(reinterpret_cast<const char*>(p_ + pos_), size_t(n));
    pos_ = (pos_ + size_t(n) + 3) & ~size_t {3};
    return s;
  }
  int32_t Count() {
    const int32_t n = I32();
    if (n < 0 || size_t(n) > n_) ok = false;
    return ok ? n : 0;
  }

private:
  const uint8_t* p_;
  size_t n_, pos_ = 0;
};

class Out {
public:
  std::vector<uint8_t> b;
  void I32(int32_t v) {
    const size_t at = b.size();
    b.resize(at + 4);
    std::memcpy(b.data() + at, &v, 4);
  }
  void Bytes(const std::string& s) {
    I32(static_cast<int32_t>(s.size()));
    b.insert(b.end(), s.begin(), s.end());
    while (b.size() % 4) b.push_back(0);
  }
};

struct CodeRecord {
  std::vector<std::string> keywords;
  std::string code;
  int32_t sourceMap = 0;
};

std::optional<CodeRecord> ReadCode(const std::string& rec) {
  In r(reinterpret_cast<const uint8_t*>(rec.data()), rec.size());
  CodeRecord c;
  r.I32();  // version
  r.I32();  // GPU program type
  for (int i = 0; i < 4; ++i) r.I32();  // stats
  for (int32_t i = 0, n = r.Count(); i < n && r.ok; ++i) c.keywords.push_back(r.Bytes());
  c.code = r.Bytes();
  c.sourceMap = r.I32();
  if (!r.ok) return std::nullopt;
  return c;
}

struct Var {
  std::string name;
  int32_t type, rows, columns, matrix, arraySize, offset;
};
struct StructVar {  // a struct member of a cbuffer (M8: GPU instancing arrays)
  std::string name;
  int32_t offset = 0, arraySize = 0, size = 0;
  std::vector<Var> members;
};
struct CBuffer {
  std::string name;
  int32_t size = 0;
  std::vector<Var> vars;
  std::vector<StructVar> structs;
};
struct Binding {
  int32_t kind = 0;  // 0 texture, 1 cbuffer, 2 buffer, 3 UAV, 4 sampler
  std::string name;
  int32_t index = 0, sampler = 0;
  uint32_t extra = 0;  // texture: dim << 1 | multisampled
};
struct Params {
  std::vector<CBuffer> cbuffers;  // [0] is the base (unnamed) one
  std::vector<Binding> bindings;
};

// The parameter tables: cbuffers (each with variables and struct members) and bindings. A 2021.2+
// parameter record is a version and these; a 2019 subprogram record carries them after its code.
std::optional<Params> ParseParams(In& r, std::string* error) {
  Params p;
  for (int32_t i = 0, n = r.Count(); i < n && r.ok; ++i) {
    CBuffer cb;
    cb.name = r.Bytes();
    cb.size = r.I32();
    const auto var = [&] {
      Var v;
      v.name = r.Bytes();
      v.type = r.I32();
      v.rows = r.I32();
      v.columns = r.I32();
      v.matrix = r.I32();
      v.arraySize = r.I32();
      v.offset = r.I32();
      return v;
    };
    for (int32_t k = 0, m = r.Count(); k < m && r.ok; ++k) cb.vars.push_back(var());
    // Struct parameters (USCSandbox's StructParameter): name, offset, array size, element size, members.
    for (int32_t k = 0, m = r.Count(); k < m && r.ok; ++k) {
      StructVar st;
      st.name = r.Bytes();
      st.offset = r.I32();
      st.arraySize = r.I32();
      st.size = r.I32();
      for (int32_t j = 0, n = r.Count(); j < n && r.ok; ++j) st.members.push_back(var());
      cb.structs.push_back(st);
    }
    p.cbuffers.push_back(cb);
  }
  for (int32_t i = 0, n = r.Count(); i < n && r.ok; ++i) {
    Binding b;
    b.name = r.Bytes();
    b.kind = r.I32();
    switch (b.kind) {
    case 0: b.index = r.I32(); b.sampler = r.I32(); b.extra = static_cast<uint32_t>(r.I32()); break;
    case 1: case 2: case 3: b.index = r.I32(); r.I32(); break;
    case 4: b.index = r.I32(); r.I32(); break;
    default: *error = "binding type " + std::to_string(b.kind); return std::nullopt;
    }
    p.bindings.push_back(b);
  }
  if (!r.ok) {
    *error = "parameter record ends early";
    return std::nullopt;
  }
  return p;
}

std::optional<Params> ReadParams(const std::string& rec, std::string* error) {
  In r(reinterpret_cast<const uint8_t*>(rec.data()), rec.size());
  r.I32();  // version
  return ParseParams(r, error);
}

// A Unity 2019.1-2020.1 subprogram record (version 201806140, M10): version, GPU program type, four
// stats, global keywords, local keywords, the code, the source map, the bind channels (count, then
// source/target pairs), then the parameter tables as above (no version of their own).
struct Record2019 {
  CodeRecord code;  // keywords: the global ones
  std::vector<std::string> localKeywords;
  Params params;
};

std::optional<Record2019> ReadRecord2019(const std::string& rec, std::string* error) {
  In r(reinterpret_cast<const uint8_t*>(rec.data()), rec.size());
  Record2019 out;
  r.I32();  // version
  r.I32();  // GPU program type
  for (int i = 0; i < 4; ++i) r.I32();  // stats
  for (int32_t i = 0, n = r.Count(); i < n && r.ok; ++i) out.code.keywords.push_back(r.Bytes());
  for (int32_t i = 0, n = r.Count(); i < n && r.ok; ++i) out.localKeywords.push_back(r.Bytes());
  out.code.code = r.Bytes();
  out.code.sourceMap = r.I32();
  for (int32_t i = 0, n = r.Count(); i < n && r.ok; ++i) { r.I32(); r.I32(); }  // bind channels
  if (!r.ok) { *error = "malformed 2019 code record"; return std::nullopt; }
  auto params = ParseParams(r, error);
  if (!params) return std::nullopt;
  out.params = std::move(*params);
  return out;
}

std::string CodeRecordBytes(const std::string& source, const CodeRecord& vs) {
  Out o;
  o.I32(kRecordVersion);
  o.I32(kTypeGles3);
  for (int i = 0; i < 4; ++i) o.I32(0);  // stats
  o.I32(static_cast<int32_t>(vs.keywords.size()));
  for (const auto& k : vs.keywords) o.Bytes(k);
  o.Bytes(source);
  o.I32(vs.sourceMap);
  o.I32(0);  // no bind channels: GLSL attributes go by name
  return std::string(o.b.begin(), o.b.end());
}

struct Ubo {
  std::string name;
  int32_t size;
  std::vector<Var> vars;
  int binding;
  std::vector<StructVar> structs;
};

std::string ParamsRecordBytes(const std::vector<Var>& globals, int32_t globalsSize, const std::vector<Ubo>& ubos,
                              const std::vector<ShaderXlat::GlslTexture>& textures) {
  Out o;
  o.I32(kRecordVersion);
  o.I32(static_cast<int32_t>(2 + ubos.size()));
  const auto vars = [&](const std::vector<Var>& list) {
    o.I32(static_cast<int32_t>(list.size()));
    for (const auto& v : list) {
      o.Bytes(v.name);
      for (const int32_t x : {v.type, v.rows, v.columns, v.matrix, v.arraySize, v.offset}) o.I32(x);
    }
  };
  const auto cbuffer = [&](const std::string& name, int32_t size, const std::vector<Var>& list,
                           const std::vector<StructVar>& structs) {
    o.Bytes(name);
    o.I32(size);
    vars(list);
    o.I32(static_cast<int32_t>(structs.size()));
    for (const auto& st : structs) {
      o.Bytes(st.name);
      for (const int32_t x : {st.offset, st.arraySize, st.size}) o.I32(x);
      vars(st.members);
    }
  };
  cbuffer("", 0, {}, {});
  cbuffer("$Globals", globalsSize, globals, {});
  for (const auto& u : ubos) cbuffer(u.name, u.size, u.vars, u.structs);
  o.I32(static_cast<int32_t>(textures.size() + ubos.size()));
  for (const auto& t : textures) {
    o.Bytes(t.name);
    o.I32(0);
    o.I32(t.unit);
    o.I32(t.sampler);
    const int dim = t.dim >= 0 && t.dim <= 6 ? t.dim : t.dim == 7 ? 6 : 2;  // HLSLCC_TEX_DIMENSION -> Unity's
    o.I32(dim << 1);
  }
  for (const auto& u : ubos) {
    o.Bytes(u.name);
    o.I32(1);
    o.I32(u.binding);
    o.I32(0);
  }
  return std::string(o.b.begin(), o.b.end());
}

// `entry`: 12 bytes per table entry (offset, length, segment) from 2019.3 on, 8 (offset, length) before.
std::vector<uint8_t> Blob(const std::vector<std::string>& records, size_t entry = 12) {
  Out o;
  o.I32(static_cast<int32_t>(records.size()));
  size_t pos = 4 + entry * records.size();
  for (const auto& r : records) {
    o.I32(static_cast<int32_t>(pos));
    o.I32(static_cast<int32_t>(r.size()));
    if (entry == 12) o.I32(0);
    pos += r.size();
  }
  for (const auto& r : records) o.b.insert(o.b.end(), r.begin(), r.end());
  return o.b;
}

// --- the shader's tree ------------------------------------------------------------------------

Value* Path(Value& v, std::initializer_list<const char*> names) {
  Value* at = &v;
  for (const char* n : names) {
    at = at ? at->Field(n) : nullptr;
  }
  return at;
}

int PlatformIndex(const Value& shader, uint32_t platform) {
  const Value* platforms = shader.Field("platforms");
  if (!platforms) return -1;
  for (size_t i = 0; i < platforms->items.size(); ++i)
    if (platforms->items[i].bits == platform) return static_cast<int>(i);
  return -1;
}

// A platform's blob as its decompressed segments. A large shader's blob (URP's UberPost) is split
// into several LZ4 segments (offsets, compressedLengths and decompressedLengths hold one entry per
// segment); the record table is at the start of segment 0, and each entry names the segment its
// record is in.
using Segments = std::vector<std::vector<uint8_t>>;

std::optional<Segments> PlatformBlob(Value& shader, uint32_t platform) {
  const int i = PlatformIndex(shader, platform);
  Value* offsets = shader.Field("offsets");
  Value* compressed = shader.Field("compressedLengths");
  Value* decompressed = shader.Field("decompressedLengths");
  Value* blob = shader.Field("compressedBlob");
  if (i < 0 || !offsets || !compressed || !decompressed || !blob) return std::nullopt;
  const size_t p = size_t(i);
  if (p >= offsets->items.size() || p >= compressed->items.size() || p >= decompressed->items.size())
    return std::nullopt;
  // Before 2021.2 (M10: 2019.2) each platform has one offset and length, not a list of segments.
  const auto entries = [](const Value& v) { return v.kind == Value::Kind::Vector ? v.items : std::vector<Value> {v}; };
  const auto off = entries(offsets->items[p]);
  const auto cl = entries(compressed->items[p]);
  const auto dl = entries(decompressed->items[p]);
  if (off.empty() || off.size() != cl.size() || off.size() != dl.size()) return std::nullopt;
  Segments segments;
  for (size_t s = 0; s < off.size(); ++s) {
    if (off[s].bits + cl[s].bits > blob->bytes.size()) return std::nullopt;
    auto data = Lz4Decompress(reinterpret_cast<const uint8_t*>(blob->bytes.data()) + off[s].bits, size_t(cl[s].bits),
                              size_t(dl[s].bits));
    if (!data) return std::nullopt;
    segments.push_back(std::move(*data));
  }
  return segments;
}

// `entry`: the record table's entry size, 12 bytes (offset, length, segment) from 2019.3, 8 before.
std::optional<std::string> Record(const Segments& segments, uint64_t index, size_t entry = 12) {
  if (segments.empty()) return std::nullopt;
  const auto& table = segments[0];
  int32_t count = 0;
  if (table.size() < 4) return std::nullopt;
  std::memcpy(&count, table.data(), 4);
  if (count < 0 || index >= uint64_t(count) || 4 + entry * (index + 1) > table.size()) return std::nullopt;
  int32_t off = 0, len = 0, segment = 0;
  std::memcpy(&off, table.data() + 4 + entry * index, 4);
  std::memcpy(&len, table.data() + 8 + entry * index, 4);
  if (entry >= 12) std::memcpy(&segment, table.data() + 12 + entry * index, 4);
  if (segment < 0 || size_t(segment) >= segments.size()) return std::nullopt;
  const auto& data = segments[size_t(segment)];
  if (off < 0 || len < 0 || size_t(off) + size_t(len) > data.size()) return std::nullopt;
  return std::string(reinterpret_cast<const char*>(data.data()) + off, size_t(len));
}

void DropPlatform(Value& shader, uint32_t platform) {
  const int i = PlatformIndex(shader, platform);
  if (i < 0) return;
  for (const char* key : {"platforms", "offsets", "compressedLengths", "decompressedLengths", "stageCounts"}) {
    Value* v = shader.Field(key);
    if (v && size_t(i) < v->items.size()) v->items.erase(v->items.begin() + i);
  }
  Value* subs = Path(shader, {"m_ParsedForm", "m_SubShaders"});
  if (!subs) return;
  for (auto& sub : subs->items) {
    Value* passes = sub.Field("m_Passes");
    if (!passes) continue;
    for (auto& pass : passes->items) {
      for (const char* stage : kStages) {
        Value* groups = Path(pass, {stage, "m_PlayerSubPrograms"});
        Value* params = Path(pass, {stage, "m_ParameterBlobIndices"});
        if (!groups) continue;
        for (size_t g = 0; g < groups->items.size(); ++g) {
          auto& group = groups->items[g].items;
          std::vector<Value>* indices = params && g < params->items.size() ? &params->items[g].items : nullptr;
          for (size_t k = group.size(); k-- > 0;) {
            const Value* type = group[k].Field("m_GpuProgramType");
            if (!type || PlatformOf(type->Int()) != platform) continue;
            group.erase(group.begin() + long(k));
            if (indices && k < indices->size()) indices->erase(indices->begin() + long(k));
          }
        }
      }
    }
  }
}

std::vector<uint64_t> Keywords(const Value& sp) {
  std::vector<uint64_t> k;
  if (const Value* kw = sp.Field("m_KeywordIndices"))
    for (const auto& i : kw->items) k.push_back(i.bits);
  std::sort(k.begin(), k.end());
  return k;
}

ShaderXlat::Variable ToVariable(const Var& v) {
  ShaderXlat::Variable x;
  x.name = v.name;
  x.type = static_cast<ShaderXlat::ParamType>(v.type);
  x.rows = v.rows;
  x.columns = v.columns;
  x.isMatrix = v.matrix > 0;
  x.arraySize = v.arraySize;
  x.offset = v.offset;
  return x;
}

ShaderXlat::Struct ToStruct(const StructVar& st) {
  ShaderXlat::Struct x {st.name, st.offset, st.arraySize, st.size, {}};
  for (const auto& m : st.members) x.members.push_back(ToVariable(m));
  return x;
}

Var FromVariable(const ShaderXlat::Variable& v) {
  return Var {v.name, static_cast<int32_t>(v.type), v.rows, v.columns, v.isMatrix ? 1 : 0, v.arraySize, v.offset};
}

// Unity's tables for one D3D11 program, as the Reflection BuildRdef takes.
ShaderXlat::Reflection ReflectionOf(const Params& params, const Value& program,
                                    const std::map<int64_t, std::string>& names) {
  ShaderXlat::Reflection r;
  const Value* common = program.Field("m_CommonParameters");
  const auto nameOf = [&](const Value& v, const char* prefix) {
    const int64_t index = v.Field("m_NameIndex")->Int();
    const auto it = names.find(index);
    return it != names.end() ? it->second : prefix + std::to_string(index);
  };
  // A cbuffer's register: from the variant's own bindings, or the ones its program shares (where
  // the game's builds keep them).
  std::map<std::string, int> registers;
  for (const auto& b : params.bindings)
    if (b.kind == 1) registers[b.name] = b.index;
  if (const Value* shared = common ? common->Field("m_ConstantBufferBindings") : nullptr)
    for (const auto& b : shared->items) registers.emplace(nameOf(b, "cb"), int(b.Field("m_Index")->Int()));
  for (const auto& cb : params.cbuffers) {
    if (cb.name.empty()) continue;  // the base buffer: empty for D3D11
    if (!registers.count(cb.name)) continue;  // bound nowhere: CompleteReflection stands in by register
    ShaderXlat::ConstantBuffer c;
    c.name = cb.name;
    c.bindPoint = registers[cb.name];
    c.size = cb.size;
    for (const auto& v : cb.vars) {
      ShaderXlat::Variable x;
      x.name = v.name;
      x.type = static_cast<ShaderXlat::ParamType>(v.type);
      x.rows = v.rows;
      x.columns = v.columns;
      x.isMatrix = v.matrix > 0;
      x.arraySize = v.arraySize;
      x.offset = v.offset;
      c.variables.push_back(x);
    }
    for (const auto& st : cb.structs) c.structs.push_back(ToStruct(st));
    r.constantBuffers.push_back(c);
  }
  const auto texture = [&](std::string name, int64_t reg, int64_t sampler, int64_t dim, bool ms) {
    ShaderXlat::Texture t;
    t.name = std::move(name);
    t.bindPoint = int(reg);
    t.samplerBindPoint = sampler >= 0 && sampler < 0x7fffffff ? int(sampler) : -1;
    t.dim = static_cast<ShaderXlat::TextureDim>(dim);
    t.multisampled = ms;
    r.textures.push_back(t);
  };
  for (const auto& b : params.bindings) {
    if (b.kind == 0) texture(b.name, b.index, b.sampler, b.extra >> 1, (b.extra & 1) != 0);
    if (b.kind == 4) r.samplers.push_back({b.name, b.index});
  }
  if (!common) return r;
  if (const Value* textures = common->Field("m_TextureParams"))
    for (const auto& t : textures->items)
      texture(nameOf(t, "tex"), t.Field("m_Index")->Int(), t.Field("m_SamplerIndex")->Int(), t.Field("m_Dim")->Int(),
              t.Field("m_MultiSampled")->bits != 0);
  if (const Value* samplers = common->Field("m_Samplers"))
    for (const auto& s : samplers->items) {
      const int64_t bind = s.Field("bindPoint")->Int();
      r.samplers.push_back({"UnityBridge_s" + std::to_string(bind), int(bind)});
    }
  // Constant buffers shared by all variants of the program, bound by name. A variant's own buffer of
  // the same name (the game's builds list it there without its variables) gets the shared variables
  // it lacks.
  if (const Value* buffers = common->Field("m_ConstantBuffers"))
    for (const auto& b : buffers->items) {
      ShaderXlat::ConstantBuffer c;
      c.name = nameOf(b, "cb");
      ShaderXlat::ConstantBuffer* own = nullptr;
      for (auto& x : r.constantBuffers) if (x.name == c.name) own = &x;
      if (!own && !registers.count(c.name)) continue;
      c.bindPoint = own ? own->bindPoint : registers[c.name];
      c.size = int(b.Field("m_Size")->Int());
      if (const Value* vectors = b.Field("m_VectorParams"))
        for (const auto& v : vectors->items) {
          ShaderXlat::Variable x;
          x.name = nameOf(v, "v");
          x.type = static_cast<ShaderXlat::ParamType>(v.Field("m_Type")->Int());
          x.columns = int(v.Field("m_Dim")->Int());
          x.arraySize = int(v.Field("m_ArraySize")->Int());
          x.offset = int(v.Field("m_Index")->Int());
          c.variables.push_back(x);
        }
      if (const Value* matrices = b.Field("m_MatrixParams"))
        for (const auto& v : matrices->items) {
          ShaderXlat::Variable x;
          x.name = nameOf(v, "m");
          x.type = static_cast<ShaderXlat::ParamType>(v.Field("m_Type")->Int());
          x.rows = int(v.Field("m_RowCount")->Int());
          x.columns = 4;
          x.isMatrix = true;
          x.arraySize = int(v.Field("m_ArraySize")->Int());
          x.offset = int(v.Field("m_Index")->Int());
          c.variables.push_back(x);
        }
      if (const Value* structs = b.Field("m_StructParams"))
        for (const auto& st : structs->items) {
          ShaderXlat::Struct x;
          x.name = nameOf(st, "s");
          x.offset = int(st.Field("m_Index")->Int());
          x.arraySize = int(st.Field("m_ArraySize")->Int());
          x.size = int(st.Field("m_StructSize")->Int());
          if (const Value* vectors = st.Field("m_VectorMembers"))
            for (const auto& v : vectors->items) {
              ShaderXlat::Variable m;
              m.name = nameOf(v, "v");
              m.type = static_cast<ShaderXlat::ParamType>(v.Field("m_Type")->Int());
              m.columns = int(v.Field("m_Dim")->Int());
              m.arraySize = int(v.Field("m_ArraySize")->Int());
              m.offset = int(v.Field("m_Index")->Int());
              x.members.push_back(m);
            }
          if (const Value* matrices = st.Field("m_MatrixMembers"))
            for (const auto& v : matrices->items) {
              ShaderXlat::Variable m;
              m.name = nameOf(v, "m");
              m.type = static_cast<ShaderXlat::ParamType>(v.Field("m_Type")->Int());
              m.rows = int(v.Field("m_RowCount")->Int());
              m.columns = 4;
              m.isMatrix = true;
              m.arraySize = int(v.Field("m_ArraySize")->Int());
              m.offset = int(v.Field("m_Index")->Int());
              x.members.push_back(m);
            }
          std::stable_sort(x.members.begin(), x.members.end(),
                           [](const auto& a, const auto& b) { return a.offset < b.offset; });
          c.structs.push_back(x);
        }
      if (!own) {
        r.constantBuffers.push_back(c);
        continue;
      }
      for (const auto& st : c.structs) {
        bool have = false;
        for (const auto& x : own->structs) have = have || x.name == st.name;
        if (!have) own->structs.push_back(st);
      }
      own->size = std::max(own->size, c.size);
      for (const auto& v : c.variables) {
        bool have = false;
        for (const auto& x : own->variables) have = have || x.name == v.name;
        if (!have) own->variables.push_back(v);
      }
    }
  return r;
}

// D3D11 code minus Unity's header (6 bytes, and 32 more from header version 2 on).
std::vector<uint8_t> StripUnityHeader(const std::string& code) {
  const size_t skip = 6 + (!code.empty() && uint8_t(code[0]) >= 2 ? 0x20 : 0);
  if (code.size() <= skip) return {};
  return std::vector<uint8_t>(code.begin() + long(skip), code.end());
}

struct Pair {
  std::string code, params;  // the GLES3 records
};

// One vertex/pixel pair translated: the GLSL program and its tables.
struct GlesOut {
  std::string source;
  std::vector<Var> globals;
  int32_t globalsSize = 0;
  std::vector<Ubo> ubos;
  std::vector<ShaderXlat::GlslTexture> textures;
};

std::optional<GlesOut> TranslateCore(const CodeRecord* codes[2], const Params* params[2], const Value& vsProg,
                                     const Value& psProg, const std::map<int64_t, std::string>& names,
                                     std::string* error, std::string* notes) {
  std::vector<uint8_t> dxbc[2];
  ShaderXlat::Reflection tables[2];  // Unity's, before CompleteReflection's stand-ins
  std::vector<uint8_t> raws[2];
  const Value* progs[2] = {&vsProg, &psProg};
  for (int s = 0; s < 2; ++s) {
    tables[s] = ReflectionOf(*params[s], *progs[s], names);
    raws[s] = StripUnityHeader(codes[s]->code);
  }
  // A uniform block both stages use must have the same members in both, or the GLSL program does
  // not link ("Field numbers of uniform block 'UnityPerCamera' differ", TextMeshPro/Distance
  // Field). Unity's tables list each stage's used variables only: both stages get the union.
  ShaderXlat::Reflection shared[2] = {tables[0], tables[1]};
  for (auto& vcb : shared[0].constantBuffers)
    for (auto& pcb : shared[1].constantBuffers) {
      if (vcb.name != pcb.name) continue;
      std::vector<ShaderXlat::Variable> all = vcb.variables;
      for (const auto& v : pcb.variables) {
        bool have = false;
        for (const auto& x : all) have = have || x.name == v.name;
        if (!have) all.push_back(v);
      }
      const auto sameNames = [](const std::vector<ShaderXlat::Variable>& a, const std::vector<ShaderXlat::Variable>& b) {
        if (a.size() != b.size()) return false;
        for (size_t k = 0; k < a.size(); ++k) if (a[k].name != b[k].name) return false;
        return true;
      };
      for (auto* pair : {&vcb, &pcb})
        for (const auto& st : (pair == &vcb ? pcb : vcb).structs) {
          bool have = false;
          for (const auto& x : pair->structs) have = have || x.name == st.name;
          if (!have) pair->structs.push_back(st);
        }
      if (sameNames(vcb.variables, pcb.variables)) continue;  // the same members in the same order already
      std::stable_sort(all.begin(), all.end(),
                       [](const ShaderXlat::Variable& a, const ShaderXlat::Variable& b) { return a.offset < b.offset; });
      vcb.variables = pcb.variables = all;
      vcb.size = pcb.size = std::max(vcb.size, pcb.size);
    }
  for (int s = 0; s < 2; ++s) {
    const auto model = ShaderXlat::ShaderModel(raws[s]);
    if (!model) { *error = "no DXBC shader model"; return std::nullopt; }
    ShaderXlat::Reflection complete = shared[s];
    std::string why;
    if (!ShaderXlat::CompleteReflection(complete, raws[s], &why, notes)) {
      *error = std::string(s ? "pixel" : "vertex") + " program: " + why;
      return std::nullopt;
    }
    dxbc[s] = ShaderXlat::WithRdef(raws[s], ShaderXlat::BuildRdef(complete, model->first, model->second));
    if (dxbc[s].empty()) { *error = "not a DXBC container"; return std::nullopt; }
  }
  const auto program = ShaderXlat::Translate(dxbc[0], dxbc[1], ShaderXlat::DefaultFlags(), error);
  if (!program) return std::nullopt;

  // The GLSL side's table: members and sizes from the D3D11 tables (HLSLcc reports no offsets).
  struct Merged {
    int32_t size = 0;
    std::vector<Var> vars;
    std::vector<StructVar> structs;
  };
  std::map<std::string, Merged> dxBuffers;
  for (const auto& t : tables)
    for (const auto& cb : t.constantBuffers) {
      auto& m = dxBuffers[cb.name];
      m.size = std::max(m.size, cb.size);
      for (const auto& v : cb.variables) {
        const Var x {v.name, static_cast<int32_t>(v.type), v.rows, v.columns, v.isMatrix ? 1 : 0, v.arraySize, v.offset};
        auto it = std::find_if(m.vars.begin(), m.vars.end(), [&](const Var& y) { return y.name == v.name; });
        if (it == m.vars.end()) m.vars.push_back(x);
        else *it = x;
      }
      for (const auto& st : cb.structs) {
        StructVar x {st.name, st.offset, st.arraySize, st.size, {}};
        for (const auto& mem : st.members) x.members.push_back(FromVariable(mem));
        auto it = std::find_if(m.structs.begin(), m.structs.end(), [&](const StructVar& y) { return y.name == st.name; });
        if (it == m.structs.end()) m.structs.push_back(x);
        else *it = x;
      }
    }
  std::vector<Var> globals;
  int32_t globalsSize = 0;
  std::vector<Ubo> ubos;
  for (const auto& b : program->buffers) {
    const auto it = dxBuffers.find(b.name);
    const Merged src = it != dxBuffers.end() ? it->second : Merged {};
    if (b.binding < 0) {
      globals = src.vars;
      globalsSize = src.size;
    } else {
      ubos.push_back({b.name, src.size, src.vars, b.binding, src.structs});
    }
  }
  return GlesOut {program->source, globals, globalsSize, ubos, program->textures};
}

std::optional<Pair> TranslatePair(const Segments& dx, uint64_t vsCode, uint64_t vsParams,
                                  uint64_t psCode, uint64_t psParams, const Value& vsProg, const Value& psProg,
                                  const std::map<int64_t, std::string>& names, std::string* error,
                                  std::string* notes) {
  CodeRecord code[2];
  Params params[2];
  const uint64_t codes[2] = {vsCode, psCode}, paramIdx[2] = {vsParams, psParams};
  for (int s = 0; s < 2; ++s) {
    const auto codeRec = Record(dx, codes[s]);
    const auto paramRec = Record(dx, paramIdx[s]);
    if (!codeRec || !paramRec) { *error = "blob index out of range"; return std::nullopt; }
    const auto c = ReadCode(*codeRec);
    if (!c) { *error = "malformed code record"; return std::nullopt; }
    code[s] = *c;
    const auto p = ReadParams(*paramRec, error);
    if (!p) return std::nullopt;
    params[s] = *p;
  }
  const CodeRecord* cs[2] = {&code[0], &code[1]};
  const Params* ps[2] = {&params[0], &params[1]};
  const auto out = TranslateCore(cs, ps, vsProg, psProg, names, error, notes);
  if (!out) return std::nullopt;
  return Pair {CodeRecordBytes(out->source, code[0]), ParamsRecordBytes(out->globals, out->globalsSize, out->ubos, out->textures)};
}

// ---- Unity 2019 (M10) ------------------------------------------------------------------------
// Records of version 201806140 carry the parameter tables after the code, and the shader's tree holds
// them again per subprogram (SerializedSubProgram). As in Unity's own 2019.2 Android shaders, a GLES3
// variant's vertex record has both stages' code and its fragment record is empty.

constexpr int32_t kRecordVersion2019 = 201806140;

void KeywordLists(Out& o, const std::vector<std::string>& global, const std::vector<std::string>& local) {
  o.I32(static_cast<int32_t>(global.size()));
  for (const auto& k : global) o.Bytes(k);
  o.I32(static_cast<int32_t>(local.size()));
  for (const auto& k : local) o.Bytes(k);
}

std::string Gles2019Record(const GlesOut& g, const Record2019& vs) {
  Out o;
  o.I32(kRecordVersion2019);
  o.I32(kTypeGles3);
  for (int i = 0; i < 4; ++i) o.I32(0);  // stats
  KeywordLists(o, vs.code.keywords, vs.localKeywords);
  o.Bytes(g.source);
  o.I32(vs.code.sourceMap);
  o.I32(0);  // no bind channels: GLSL attributes go by name
  const std::string params = ParamsRecordBytes(g.globals, g.globalsSize, g.ubos, g.textures);
  std::string out(o.b.begin(), o.b.end());
  return out + params.substr(4);  // without the parameter record's version
}

std::string Empty2019Record(const Record2019& ps) {
  Out o;
  o.I32(kRecordVersion2019);
  o.I32(kTypeGles3);
  for (int i = 0; i < 4; ++i) o.I32(0);
  KeywordLists(o, ps.code.keywords, ps.localKeywords);
  o.Bytes("");
  o.I32(0);  // source map
  o.I32(0);  // bind channels
  o.I32(1);  // one cbuffer: the empty base one
  o.Bytes("");
  o.I32(0);
  o.I32(0);
  o.I32(0);
  o.I32(0);  // no bindings
  return std::string(o.b.begin(), o.b.end());
}

// The pass's name table (m_NameIndices: name -> index), extended with names it does not have yet.
class NameTable {
public:
  explicit NameTable(Value* map) : map_(map) {
    if (map_) for (const auto& pair : map_->items) {
      const int64_t i = pair.items[1].Int();
      index_[pair.items[0].bytes] = i;
      next_ = std::max(next_, i + 1);
    }
  }
  int64_t Index(const std::string& name) {
    if (const auto it = index_.find(name); it != index_.end()) return it->second;
    const int64_t i = next_++;
    index_[name] = i;
    if (map_) {
      Value e = TypeTree::NewElement(*map_);
      e.items[0].bytes = name;
      e.items[1].SetInt(i);
      const auto at = std::lower_bound(map_->items.begin(), map_->items.end(), name,
                                       [](const Value& v, const std::string& n) { return v.items[0].bytes < n; });
      map_->items.insert(at, std::move(e));
    }
    return i;
  }

private:
  Value* map_;
  std::map<std::string, int64_t> index_;
  int64_t next_ = 0;
};

void ClearParams(Value& entry) {
  for (const char* key : {"m_VectorParams", "m_MatrixParams", "m_TextureParams", "m_BufferParams", "m_ConstantBuffers",
                          "m_ConstantBufferBindings", "m_UAVParams", "m_Samplers"})
    if (Value* v = entry.Field(key)) v->items.clear();
  if (Value* ch = Path(entry, {"m_Channels", "m_Channels"})) ch->items.clear();
}

// A variable as a VectorParameter or MatrixParameter element of `vectors`/`matrices`.
void AddVar(Value* vectors, Value* matrices, const Var& v, NameTable& names) {
  Value* list = v.matrix ? matrices : vectors;
  if (!list) return;
  Value e = TypeTree::NewElement(*list);
  e.Field("m_NameIndex")->SetInt(names.Index(v.name));
  e.Field("m_Index")->SetInt(v.offset);
  e.Field("m_ArraySize")->SetInt(v.arraySize);
  e.Field("m_Type")->SetInt(v.type);
  if (v.matrix) e.Field("m_RowCount")->SetInt(v.rows);
  else e.Field("m_Dim")->SetInt(v.columns);
  list->items.push_back(std::move(e));
}

void AddCBuffer(Value& entry, const std::string& name, int32_t size, const std::vector<Var>& vars,
                const std::vector<StructVar>& structs, NameTable& names) {
  Value* cbs = entry.Field("m_ConstantBuffers");
  if (!cbs) return;
  Value cb = TypeTree::NewElement(*cbs);
  cb.Field("m_NameIndex")->SetInt(names.Index(name));
  cb.Field("m_Size")->SetInt(size);
  for (const auto& v : vars) AddVar(cb.Field("m_VectorParams"), cb.Field("m_MatrixParams"), v, names);
  if (Value* sps = cb.Field("m_StructParams"))
    for (const auto& st : structs) {
      Value sp = TypeTree::NewElement(*sps);
      sp.Field("m_NameIndex")->SetInt(names.Index(st.name));
      sp.Field("m_Index")->SetInt(st.offset);
      sp.Field("m_ArraySize")->SetInt(st.arraySize);
      sp.Field("m_StructSize")->SetInt(st.size);
      for (const auto& m : st.members) AddVar(sp.Field("m_VectorMembers"), sp.Field("m_MatrixMembers"), m, names);
      sps->items.push_back(std::move(sp));
    }
  cbs->items.push_back(std::move(cb));
}

// The GLES3 tables in the subprogram's tree entry, matching its record.
void SetTreeParams(Value& entry, const GlesOut& g, NameTable& names) {
  ClearParams(entry);
  if (!g.globals.empty()) AddCBuffer(entry, "$Globals", g.globalsSize, g.globals, {}, names);
  for (const auto& u : g.ubos) {
    AddCBuffer(entry, u.name, u.size, u.vars, u.structs, names);
    if (Value* bindings = entry.Field("m_ConstantBufferBindings")) {
      Value b = TypeTree::NewElement(*bindings);
      b.Field("m_NameIndex")->SetInt(names.Index(u.name));
      b.Field("m_Index")->SetInt(u.binding);
      bindings->items.push_back(std::move(b));
    }
  }
  if (Value* textures = entry.Field("m_TextureParams"))
    for (const auto& t : g.textures) {
      Value e = TypeTree::NewElement(*textures);
      e.Field("m_NameIndex")->SetInt(names.Index(t.name));
      e.Field("m_Index")->SetInt(t.unit);
      e.Field("m_SamplerIndex")->SetInt(t.sampler);
      e.Field("m_MultiSampled")->bits = t.multisampled ? 1 : 0;
      const int dim = t.dim >= 0 && t.dim <= 6 ? t.dim : t.dim == 7 ? 6 : 2;  // HLSLCC_TEX_DIMENSION -> Unity's
      e.Field("m_Dim")->SetInt(dim);
      textures->items.push_back(std::move(e));
    }
}

constexpr int kTierCount = 3;  // graphics tiers 0..2; a subprogram for all of them says 3

// A 2019 subprogram's variant key: its global and local keywords and its hardware tier.
std::vector<int64_t> VariantKey(const Value& sp) {
  std::vector<int64_t> k;
  if (const Value* kw = sp.Field("m_GlobalKeywordIndices")) for (const auto& i : kw->items) k.push_back(int64_t(i.bits));
  std::sort(k.begin(), k.end());
  std::vector<int64_t> local;
  if (const Value* kw = sp.Field("m_LocalKeywordIndices")) for (const auto& i : kw->items) local.push_back(int64_t(i.bits));
  std::sort(local.begin(), local.end());
  k.push_back(-1);
  k.insert(k.end(), local.begin(), local.end());
  k.push_back(-2);
  if (const Value* tier = sp.Field("m_ShaderHardwareTier")) k.push_back(tier->Int());
  return k;
}

} // namespace

bool SetAndroidGraphicsApis(Value& settings, Stats* stats) {
  Value* apis = settings.Field("m_GraphicsAPIs");
  if (!apis || apis->kind != Value::Kind::Vector) return false;
  std::string had;
  for (const auto& a : apis->items) {
    const int64_t api = a.Int();
    if (api == kApiGles2 || api == kApiGles3 || api == kApiVulkan) return false;  // an Android build's list
    had += (had.empty() ? "" : ", ") + std::to_string(api);
  }
  Value gles3 = TypeTree::NewElement(*apis);
  gles3.SetInt(kApiGles3);
  apis->items = {gles3};
  const std::string line = "BuildSettings: graphics APIs [" + had + "] -> [OpenGLES3]";
  stats->log += line + "\n";
  if (stats->progress) stats->progress(line);
  stats->graphicsApis = true;
  return true;
}

std::optional<std::vector<uint8_t>> Lz4Decompress(const uint8_t* src, size_t n, size_t size) {
  std::vector<uint8_t> out;
  out.reserve(size);
  size_t i = 0;
  const auto length = [&](size_t base) -> std::optional<size_t> {
    size_t len = base;
    if (base != 15) return len;
    while (true) {
      if (i >= n) return std::nullopt;
      const uint8_t b = src[i++];
      len += b;
      if (b != 255) return len;
    }
  };
  while (i < n) {
    const uint8_t token = src[i++];
    const auto lit = length(token >> 4);
    if (!lit || *lit > n - i || out.size() + *lit > size) return std::nullopt;
    out.insert(out.end(), src + i, src + i + *lit);
    i += *lit;
    if (i == n) break;  // the last sequence has literals only
    if (i + 2 > n) return std::nullopt;
    const size_t offset = size_t(src[i]) | size_t(src[i + 1]) << 8;
    i += 2;
    const auto match = length(token & 15);
    if (!match || offset == 0 || offset > out.size() || out.size() + *match + 4 > size) return std::nullopt;
    const size_t from = out.size() - offset;
    for (size_t k = 0; k < *match + 4; ++k) out.push_back(out[from + k]);  // may overlap itself
  }
  if (out.size() != size) return std::nullopt;
  return out;
}

std::vector<uint8_t> Lz4Literals(const std::vector<uint8_t>& data) {
  std::vector<uint8_t> out;
  const size_t n = data.size();
  out.push_back(static_cast<uint8_t>(std::min<size_t>(n, 15) << 4));
  if (n >= 15) {
    size_t rest = n - 15;
    for (; rest >= 255; rest -= 255) out.push_back(255);
    out.push_back(static_cast<uint8_t>(rest));
  }
  out.insert(out.end(), data.begin(), data.end());
  return out;
}

// One pass of a 2019 shader: a GLES3 vertex subprogram (both stages' code) and an empty fragment one for
// each D3D11 vertex/pixel pair with the same keywords and tier. Variants that share their D3D11 records
// (the tiers, mostly) share the GLES3 records too.
void Add2019Pass(Value& pass, const Segments& dx, std::vector<std::string>& records, const std::string& name,
                 Stats* stats, int& done, int& failed) {
  std::map<int64_t, std::string> names;
  if (const Value* map = pass.Field("m_NameIndices"))
    for (const auto& pair : map->items) names[pair.items[1].Int()] = pair.items[0].bytes;
  NameTable table(pass.Field("m_NameIndices"));
  Value* vsp = pass.Field("progVertex");
  Value* psp = pass.Field("progFragment");
  Value* vsSubs = vsp ? vsp->Field("m_SubPrograms") : nullptr;
  Value* psSubs = psp ? psp->Field("m_SubPrograms") : nullptr;
  if (!vsSubs || !psSubs) return;
  std::map<std::vector<int64_t>, size_t> psByKey;
  for (size_t k = 0; k < psSubs->items.size(); ++k)
    if (PlatformOf(psSubs->items[k].Field("m_GpuProgramType")->Int()) == kD3D11) psByKey[VariantKey(psSubs->items[k])] = k;
  struct Made { uint64_t vs, ps; GlesOut out; };
  std::map<std::pair<uint64_t, uint64_t>, Made> made;
  std::vector<Value> addedVs, addedPs;
  for (const auto& vsEntry : vsSubs->items) {
    if (PlatformOf(vsEntry.Field("m_GpuProgramType")->Int()) != kD3D11) continue;
    const auto ps = psByKey.find(VariantKey(vsEntry));
    if (ps == psByKey.end()) continue;
    const Value& psEntry = psSubs->items[ps->second];
    const uint64_t vsBlob = vsEntry.Field("m_BlobIndex")->bits, psBlob = psEntry.Field("m_BlobIndex")->bits;
    auto it = made.find({vsBlob, psBlob});
    if (it == made.end()) {
      std::string error, notes;
      const auto vsRec = Record(dx, vsBlob, 8), psRec = Record(dx, psBlob, 8);
      std::optional<Record2019> r[2];
      if (vsRec && psRec) { r[0] = ReadRecord2019(*vsRec, &error); if (r[0]) r[1] = ReadRecord2019(*psRec, &error); }
      else error = "blob index out of range";
      std::optional<GlesOut> out;
      if (r[0] && r[1]) {
        const CodeRecord* cs[2] = {&r[0]->code, &r[1]->code};
        const Params* pp[2] = {&r[0]->params, &r[1]->params};
        out = TranslateCore(cs, pp, *vsp, *psp, names, &error, &notes);
      }
      for (auto& c : notes) if (c == '\n') c = ' ';
      if (!notes.empty()) {
        ++stats->standIns;
        if (stats->progress && stats->standIns <= 5) stats->progress(name + ": stand-ins: " + notes);
      }
      if (!out) {
        ++failed;
        stats->log += name + ": not translated: " + error + "\n";
        if (stats->progress && failed <= 3) stats->progress(name + ": not translated: " + error);
        made[{vsBlob, psBlob}] = Made {UINT64_MAX, UINT64_MAX, {}};
        continue;
      }
      records.push_back(Gles2019Record(*out, *r[0]));
      const uint64_t vsIndex = records.size() - 1;
      records.push_back(Empty2019Record(*r[1]));
      it = made.emplace(std::make_pair(vsBlob, psBlob), Made {vsIndex, records.size() - 1, *out}).first;
      ++done;
    }
    if (it->second.vs == UINT64_MAX) continue;
    Value v = vsEntry;  // same keywords, tier and requirements
    v.Field("m_BlobIndex")->bits = it->second.vs;
    v.Field("m_GpuProgramType")->SetInt(kTypeGles3);
    SetTreeParams(v, it->second.out, table);
    Value f = psEntry;
    f.Field("m_BlobIndex")->bits = it->second.ps;
    f.Field("m_GpuProgramType")->SetInt(kTypeGles3);
    ClearParams(f);
    if (Value* sm = Path(f, {"m_Channels", "m_SourceMap"})) sm->SetInt(0);
    // D3D11 compiles a variant once for all tiers (m_ShaderHardwareTier 3, the tier count); Unity's own
    // GLES3 programs always come per tier (0, 1, 2), and the GLES player picks by its tier (run 143: every
    // converted 2019 shader rejected, pink). So a tier-independent entry becomes three.
    Value* vt = v.Field("m_ShaderHardwareTier");
    Value* ft = f.Field("m_ShaderHardwareTier");
    if (vt && ft && vt->Int() == kTierCount) {
      for (int t = 0; t < kTierCount; ++t) {
        vt->SetInt(t);
        ft->SetInt(t);
        addedVs.push_back(v);
        addedPs.push_back(f);
      }
      continue;
    }
    addedVs.push_back(std::move(v));
    addedPs.push_back(std::move(f));
  }
  vsSubs->items.insert(vsSubs->items.end(), addedVs.begin(), addedVs.end());
  psSubs->items.insert(psSubs->items.end(), addedPs.begin(), addedPs.end());
}

bool AddGles3(Value& shader, bool replace, Stats* stats) {
  if (PlatformIndex(shader, kD3D11) < 0) return false;
  if (PlatformIndex(shader, kGles3x) >= 0) {
    if (!replace) return false;
    DropPlatform(shader, kGles3x);
  }
  const Value* nameValue = Path(shader, {"m_ParsedForm", "m_Name"});
  const std::string name = nameValue ? nameValue->bytes : "?";
  const auto dx = PlatformBlob(shader, kD3D11);
  if (!dx) {
    stats->log += name + ": D3D11 blob unreadable\n";
    return false;
  }
  Value* subs = Path(shader, {"m_ParsedForm", "m_SubShaders"});
  if (!subs) return false;

  if (stats->progress) stats->progress(name + ": translating");
  std::vector<std::string> records;
  int done = 0, failed = 0;
  bool is2019 = false;  // 2019.1-2019.2 records: 8-byte table entries (run 145: every shader rejected)
  for (auto& sub : subs->items) {
    Value* passes = sub.Field("m_Passes");
    if (!passes) continue;
    for (auto& pass : passes->items) {
      if (Path(pass, {"progVertex", "m_SubPrograms"})) {  // Unity 2019 (M10)
        Add2019Pass(pass, *dx, records, name, stats, done, failed);
        is2019 = true;
        continue;
      }
      std::map<int64_t, std::string> names;
      if (const Value* map = pass.Field("m_NameIndices"))
        for (const auto& pair : map->items) names[pair.items[1].Int()] = pair.items[0].bytes;
      Value* vsp = pass.Field("progVertex");
      Value* psp = pass.Field("progFragment");
      Value* vsGroups = vsp ? vsp->Field("m_PlayerSubPrograms") : nullptr;
      Value* vsParams = vsp ? vsp->Field("m_ParameterBlobIndices") : nullptr;
      Value* psGroups = psp ? psp->Field("m_PlayerSubPrograms") : nullptr;
      Value* psParams = psp ? psp->Field("m_ParameterBlobIndices") : nullptr;
      if (!vsGroups || !vsParams || !psGroups || !psParams) continue;
      for (size_t g = 0; g < vsGroups->items.size(); ++g) {
        if (g >= psGroups->items.size() || g >= vsParams->items.size() || g >= psParams->items.size()) break;
        std::map<std::vector<uint64_t>, std::pair<uint64_t, uint64_t>> psByKeywords;  // code, params
        const auto& psGroup = psGroups->items[g].items;
        for (size_t k = 0; k < psGroup.size() && k < psParams->items[g].items.size(); ++k)
          if (PlatformOf(psGroup[k].Field("m_GpuProgramType")->Int()) == kD3D11)
            psByKeywords[Keywords(psGroup[k])] = {psGroup[k].Field("m_BlobIndex")->bits,
                                                  psParams->items[g].items[k].bits};
        auto& group = vsGroups->items[g].items;
        auto& groupParams = vsParams->items[g].items;
        std::vector<Value> added, addedParams;
        for (size_t k = 0; k < group.size() && k < groupParams.size(); ++k) {
          if (PlatformOf(group[k].Field("m_GpuProgramType")->Int()) != kD3D11) continue;
          const auto ps = psByKeywords.find(Keywords(group[k]));
          if (ps == psByKeywords.end()) continue;
          std::string error, notes;
          const auto pair = TranslatePair(*dx, group[k].Field("m_BlobIndex")->bits, groupParams[k].bits,
                                          ps->second.first, ps->second.second, *vsp, *psp, names, &error, &notes);
          for (auto& c : notes) if (c == '\n') c = ' ';
          if (!notes.empty()) {
            ++stats->standIns;
            if (stats->progress && stats->standIns <= 5) stats->progress(name + ": stand-ins: " + notes);
          }
          if (!pair) {
            ++failed;
            stats->log += name + ": not translated: " + error + "\n";
            if (stats->progress && failed <= 3) stats->progress(name + ": not translated: " + error);
            continue;
          }
          records.push_back(pair->params);
          Value param = groupParams[k];
          param.bits = records.size() - 1;
          records.push_back(pair->code);
          Value entry = group[k];  // same keywords and requirements
          entry.Field("m_BlobIndex")->bits = records.size() - 1;
          entry.Field("m_GpuProgramType")->SetInt(kTypeGles3);
          added.push_back(std::move(entry));
          addedParams.push_back(std::move(param));
          ++done;
        }
        group.insert(group.end(), added.begin(), added.end());
        groupParams.insert(groupParams.end(), addedParams.begin(), addedParams.end());
      }
    }
  }

  const auto data = Blob(records, is2019 ? 8 : 12);
  const auto packed = Lz4Literals(data);
  Value* blob = shader.Field("compressedBlob");
  const int d3d = PlatformIndex(shader, kD3D11);
  const auto append = [&](const char* key, uint64_t v) {  // a copy of D3D11's entry with `v`
    Value* list = shader.Field(key);
    if (!list) return;  // stageCounts: not before 2021.2
    Value item = list->items[size_t(d3d)];
    if (item.kind == Value::Kind::Vector) item.items.resize(1), item.items[0].bits = v;
    else item.bits = v;
    list->items.push_back(std::move(item));
  };
  append("offsets", blob->bytes.size());
  append("compressedLengths", packed.size());
  append("decompressedLengths", data.size());
  append("stageCounts", 1);
  append("platforms", kGles3x);  // last: `d3d` indexes the others
  blob->bytes.append(packed.begin(), packed.end());
  stats->log += name + ": " + std::to_string(done) + " GLES3 programs added, " + std::to_string(failed) +
                " not translated\n";
  stats->programs += done;
  stats->failed += failed;
  ++stats->shaders;
  return true;
}

std::optional<std::vector<uint8_t>> ConvertFile(const uint8_t* data, size_t size, bool replace, Stats* stats,
                                                std::string* error, UnityTextures::TextureIO* textures) {
  const auto file = UnityFile::Parse(data, size, error);
  if (!file) return std::nullopt;
  const TypeTree::Trees* trees = TypeTree::TreesFor(file->unityVersion);
  if (!trees) {
    *error = "Unity " + file->unityVersion + ": only 2019.2, 2021.3, 2022.3 and 6000.3 files are known";
    return std::nullopt;
  }
  std::vector<UnityFile::Replacement> replacements;
  for (size_t i = 0; i < file->objects.size(); ++i) {
    const auto& o = file->objects[i];
    if (o.classId == kBuildSettingsClass) {
      const uint8_t* bytes = data + file->dataOffset + o.byteStart;
      std::string why;
      auto settings = TypeTree::Read(trees->buildSettings, bytes, o.byteSize, &why);
      if (settings && TypeTree::Write(*settings) != std::vector<uint8_t>(bytes, bytes + o.byteSize))
        settings.reset(), why = std::string("does not match the ") + trees->version + " type tree";
      if (!settings) {
        stats->log += "BuildSettings: " + why + "\n";
        if (stats->progress) stats->progress("BuildSettings: " + why);
      } else if (SetAndroidGraphicsApis(*settings, stats)) {
        replacements.push_back({i, TypeTree::Write(*settings)});
      }
      continue;
    }
    if (o.classId == kTexture2DClass && textures) {
      const uint8_t* bytes = data + file->dataOffset + o.byteStart;
      std::string why;
      auto texture = TypeTree::Read(trees->texture2d, bytes, o.byteSize, &why);
      if (texture && TypeTree::Write(*texture) != std::vector<uint8_t>(bytes, bytes + o.byteSize))
        texture.reset(), why = std::string("does not match the ") + trees->version + " type tree";
      if (texture && UnityTextures::ToRgba32(*texture, *textures, &why)) {
        replacements.push_back({i, TypeTree::Write(*texture)});
        ++stats->textures;
      } else if (!why.empty()) {
        if (++stats->textureErrors <= 3 && stats->progress) stats->progress("texture not converted: " + why);
        stats->log += "texture not converted: " + why + "\n";
      }
      continue;
    }
    if (o.classId != kShaderClass) continue;
    std::string why;
    if (stats->progress)
      stats->progress("object " + std::to_string(o.pathId) + ": reading " + std::to_string(o.byteSize) + " bytes");
    auto shader = TypeTree::Read(trees->shader, data + file->dataOffset + o.byteStart, o.byteSize, &why);
    // Only a shader that writes back to its own bytes is one the built-in type tree describes.
    const uint8_t* original = data + file->dataOffset + o.byteStart;
    if (shader && TypeTree::Write(*shader) != std::vector<uint8_t>(original, original + o.byteSize))
      shader.reset(), why = std::string("does not match the ") + trees->version + " type tree";
    if (!shader) {
      stats->log += "shader object " + std::to_string(o.pathId) + ": " + why + "\n";
      continue;
    }
    if (AddGles3(*shader, replace, stats)) replacements.push_back({i, TypeTree::Write(*shader)});
  }
  if (replacements.empty()) {
    *error = "nothing to convert";
    return std::nullopt;
  }
  return UnityFile::Rebuild(*file, data, size, replacements);
}

} // namespace UnityBridge::ShaderGles3
