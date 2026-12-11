// Backend-independent parts of Gpu: the effects folder.
#include "gpu.h"

bool Gpu::reloadEffects() {
    if (effectsDir.empty()) return false;
    bool changed = false;
    std::vector<bool> seen(effects.size(), false);
    for (auto& f : plat::list(effectsDir, L".hlsl")) {
        std::string name = narrow(f.name.substr(0, f.name.size() - 5));
        size_t i = 0;
        while (i < effects.size() && effects[i].name != name) i++;
        if (i == effects.size()) { effects.push_back({}); seen.push_back(false); effects[i].name = name; }
        seen[i] = true;
        Effect& e = effects[i];
        if ((e.ok() || !e.error.empty()) && e.mtime == f.mtime) continue;   // unchanged since the last try
        e.path = effectsDir + plat::kSep + f.name;
        e.mtime = f.mtime;
        std::string code;
        if (FILE* fp = plat::open(e.path, "rb")) {
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) code.append(buf, n);
            fclose(fp);
        }
        if (code.size() >= 3 && (uint8_t)code[0] == 0xEF) code = code.substr(3);   // UTF-8 BOM
        std::string err;
        if (compileEffect(code, e, err)) { e.error.clear(); logf("efeito %s carregado", name.c_str()); }
        else { e.error = err; logf("efeito %s com erro: %s", name.c_str(), err.c_str()); }
        changed = true;
    }
    for (size_t i = effects.size(); i-- > 0;)
        if (!seen[i]) { effects.erase(effects.begin() + i); changed = true; }
    return changed;
}

const Effect* Gpu::effect(const std::string& name) const {
    for (auto& e : effects) if (e.name == name) return &e;
    return nullptr;
}
