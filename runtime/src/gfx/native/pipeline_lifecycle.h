// SPDX-License-Identifier: GPL-3.0-or-later
// Clearing the lists of shader variants: a module is destroyed only by the list that made it (nvn_pipeline.cpp).
#pragma once

namespace native_life {

// These maps can borrow the plain or HDR module. A preparation batch can
// release its ShaderInfo storage before the next one. Inspect values only.
template<class Alpha, class Gain, class Frag, class IntSamplers, class Destroy>
void clear_special_modules(Alpha& alpha, Gain& gain, Frag& frag, IntSamplers& variants, Destroy destroy) {
    for (const auto& kv : alpha) if (kv.second.first && kv.second.second) destroy(kv.second.first);
    for (const auto& kv : gain) if (kv.second) destroy(kv.second);
    for (const auto& kv : frag) if (kv.second.first && kv.second.second) destroy(kv.second.first);
    for (const auto& kv : variants) if (kv.second) destroy(kv.second);
    alpha.clear();
    gain.clear();
    frag.clear();
    variants.clear();
}

// The gain flag belongs to the shader and survives cache clears. Retain
// the translated words alongside it so later batches rebuild the same module.
template<class Words, class Key>
const typename Words::mapped_type* retained_gain(const Words& words, Key key) {
    const auto i = words.find(key);
    return i == words.end() ? nullptr : &i->second;
}

} // namespace native_life
