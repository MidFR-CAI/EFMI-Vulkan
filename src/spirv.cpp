#include "spirv.h"

#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace efmivulkan::spirv {
namespace {

constexpr uint32_t kMagic = 0x07230203;
// Opcodes.
constexpr uint32_t kOpTypeArray = 28, kOpTypeRuntimeArray = 29, kOpTypeStruct = 30, kOpTypePointer = 32, kOpVariable = 59, kOpDecorate = 71;
// Decorations.
constexpr uint32_t kBlock = 2, kBufferBlock = 3, kBinding = 33, kDescriptorSet = 34;
// Storage classes.
constexpr uint32_t kUniform = 2, kStorageBuffer = 12;

}  // namespace

std::vector<Resource> Resources(const uint32_t* code, size_t words) {
    std::vector<Resource> out;
    if (!code || words < 5 || code[0] != kMagic) return out;
    std::unordered_map<uint32_t, uint32_t> set, binding;    // Id -> decoration value.
    std::unordered_set<uint32_t> block, bufferBlock;        // Struct type ids.
    std::unordered_map<uint32_t, uint32_t> pointee, array;  // Pointer type -> type; array type -> element.
    struct Variable {
        uint32_t id, type, storage;
    };
    std::vector<Variable> variables;
    for (size_t at = 5; at < words;) {
        const uint32_t count = code[at] >> 16, op = code[at] & 0xffff;
        if (count == 0 || at + count > words) break;
        const uint32_t* w = code + at;
        if (op == kOpDecorate && count >= 3) {
            if (w[2] == kDescriptorSet && count >= 4) set[w[1]] = w[3];
            if (w[2] == kBinding && count >= 4) binding[w[1]] = w[3];
            if (w[2] == kBlock) block.insert(w[1]);
            if (w[2] == kBufferBlock) bufferBlock.insert(w[1]);
        } else if (op == kOpTypePointer && count >= 4) {
            pointee[w[1]] = w[3];
        } else if ((op == kOpTypeArray || op == kOpTypeRuntimeArray) && count >= 3) {
            array[w[1]] = w[2];
        } else if (op == kOpVariable && count >= 4) {
            variables.push_back({w[2], w[1], w[3]});
        }
        at += count;
    }
    for (const Variable& v : variables) {
        const auto s = set.find(v.id), b = binding.find(v.id);
        if (s == set.end() || b == binding.end()) continue;
        uint32_t type = pointee.count(v.type) ? pointee[v.type] : 0;
        for (int depth = 0; depth < 4 && array.count(type); ++depth) type = array[type];  // Descriptor arrays.
        Resource r{s->second, b->second, Kind::kOther};
        if (v.storage == kStorageBuffer || (v.storage == kUniform && bufferBlock.count(type))) {
            r.kind = Kind::kStorageBuffer;
        } else if (v.storage == kUniform) {
            r.kind = Kind::kUniformBuffer;
        }
        out.push_back(r);
    }
    return out;
}

int RemoveCensorFade(std::vector<uint32_t>& code) {
    const size_t words = code.size();
    if (words < 5 || code[0] != kMagic) return 0;
    constexpr uint32_t kOpExtInstImport = 11, kOpExtInst = 12, kOpTypeFloat = 22, kOpConstant = 43, kOpLoad = 61, kOpAccessChain = 65,
                       kOpInBoundsAccessChain = 66, kOpCompositeExtract = 81, kOpLabel = 248, kOpBranchConditional = 250, kOpKill = 252,
                       kOpTerminateInvocation = 4416;
    constexpr uint32_t kFMax = 40, kNMax = 80;
    constexpr uint32_t kPushConstant = 9;
    // Opcodes whose result id is their second word (after the result type).
    const auto hasResult = [](uint32_t op) {
        switch (op) {
            case 12: case 41: case 42: case 43: case 44: case 59: case 61: case 65: case 66: case 79: case 80: case 81: case 148: case 169: case 245:
                return true;
            default:
                return (op >= 87 && op <= 95) || (op >= 109 && op <= 116) || op == 124 || (op >= 126 && op <= 200);
        }
    };
    uint32_t glsl = 0;
    std::unordered_map<uint32_t, size_t> def;          // Result id -> instruction offset.
    std::unordered_map<uint32_t, uint32_t> storage;    // Variable -> storage class.
    std::unordered_set<uint32_t> float32, dither;      // Float types; the noise's 52.9829 constants.
    std::unordered_map<uint32_t, uint32_t> zero;       // Float type -> its 0.0 constant.
    std::unordered_set<uint32_t> killBlocks;
    std::vector<size_t> branches;
    uint32_t label = 0;
    for (size_t at = 5; at < words;) {
        const uint32_t count = code[at] >> 16, op = code[at] & 0xffff;
        if (count == 0 || at + count > words) return 0;
        const uint32_t* w = code.data() + at;
        if (op == kOpExtInstImport && count >= 3) {
            const char* name = reinterpret_cast<const char*>(w + 2);
            if (strncmp(name, "GLSL.std.450", (count - 2) * 4) == 0) glsl = w[1];
        } else if (op == kOpTypeFloat && count >= 3 && w[2] == 32) {
            float32.insert(w[1]);
        } else if (op == kOpConstant && count >= 4 && float32.count(w[1])) {
            float v;
            std::memcpy(&v, &w[3], 4);
            if (w[3] == 0 && !zero.count(w[1])) zero[w[1]] = w[2];
            if (v > 52.98f && v < 52.99f) dither.insert(w[2]);
        } else if (op == kOpVariable && count >= 4) {
            storage[w[2]] = w[3];
        } else if (op == kOpLabel && count >= 2) {
            label = w[1];
        } else if (op == kOpKill || op == kOpTerminateInvocation) {
            killBlocks.insert(label);
        } else if (op == kOpBranchConditional && count >= 4) {
            branches.push_back(at);
        }
        if (hasResult(op) && count >= 3) def[w[2]] = at;
        at += count;
    }
    if (!glsl || dither.empty() || killBlocks.empty()) return 0;

    // The variable a value was read from, through loads, access chains and extracts; 0 if none.
    const auto rootVariable = [&](uint32_t id) -> uint32_t {
        for (int depth = 0; depth < 8; ++depth) {
            if (storage.count(id)) return id;
            const auto it = def.find(id);
            if (it == def.end()) return 0;
            const uint32_t op = code[it->second] & 0xffff;
            if (op != kOpLoad && op != kOpAccessChain && op != kOpInBoundsAccessChain && op != kOpCompositeExtract) return 0;
            id = code[it->second + 3];
        }
        return 0;
    };
    int changed = 0;
    for (size_t at : branches) {
        const uint32_t* w = code.data() + at;
        if (!killBlocks.count(w[2]) && !killBlocks.count(w[3])) continue;
        // Everything the condition depends on.
        std::vector<uint32_t> stack{w[1]};
        std::unordered_set<uint32_t> seen;
        bool noise = false;
        std::vector<size_t> maxes;
        while (!stack.empty() && seen.size() < 20000) {
            const uint32_t id = stack.back();
            stack.pop_back();
            if (!seen.insert(id).second) continue;
            if (dither.count(id)) noise = true;
            const auto it = def.find(id);
            if (it == def.end()) continue;
            const size_t d = it->second;
            const uint32_t count = code[d] >> 16, op = code[d] & 0xffff;
            if (op == kOpVariable || op == kOpConstant) continue;
            size_t first = d + 3;
            if (op == kOpExtInst) {
                first = d + 5;  // After the set and the instruction number.
                if (count == 7 && code[d + 3] == glsl && (code[d + 4] == kFMax || code[d + 4] == kNMax)) {
                    const uint32_t a = rootVariable(code[d + 5]), b = rootVariable(code[d + 6]);
                    const uint32_t sc = a ? storage[a] : 0;
                    if (a && a == b && (sc == kUniform || sc == kStorageBuffer || sc == kPushConstant)) maxes.push_back(d);
                }
            } else if (op == kOpCompositeExtract) {
                stack.push_back(code[d + 3]);  // The rest are literal indices.
                continue;
            }
            for (size_t i = first; i < d + count; ++i) stack.push_back(code[i]);
        }
        if (!noise) continue;
        for (size_t d : maxes) {
            const auto z = zero.find(code[d + 1]);
            if (z == zero.end()) continue;
            if (code[d + 5] == z->second && code[d + 6] == z->second) continue;
            code[d + 5] = code[d + 6] = z->second;  // max(0, 0).
            ++changed;
        }
    }
    return changed;
}

}  // namespace efmivulkan::spirv
