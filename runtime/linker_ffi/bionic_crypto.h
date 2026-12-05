#pragma once

#include "dbt_internal.h"

namespace wa::softmmu {
class CpuAccess;
}

namespace wa::dbt {

uint64_t AccelerateCryptoRelocation(wa_dbt& dbt, softmmu::CpuAccess& memory, const ImportScope& imports,
                                    const LoadedImage& caller, std::string_view name, uint64_t entry, bool defined);
void DestroyGuestCrypto(const BionicState& state) noexcept;

#ifdef WA_GUEST_BORINGSSL

inline constexpr std::string_view kGuestCryptoLibrary = "libttcrypto.so";
inline constexpr size_t kMaxCryptoBuffer = 64 * 1024;

int32_t CallGuestCrypto(wa_host_call_ctx_t& ctx, void* original, size_t stack_words = 0);
wa_host_symbol_fn FindAeadBinding(softmmu::CpuAccess& memory, const LoadedImage& provider,
                                 std::string_view caller, std::string_view name);

#endif

} // namespace wa::dbt
