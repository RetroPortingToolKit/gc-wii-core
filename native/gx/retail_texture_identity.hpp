// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <unordered_map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
namespace gcnllr {
class RetailTextureIdentity {
public:
    RetailTextureIdentity()=default;
    RetailTextureIdentity(const RetailTextureIdentity&)=delete;
    RetailTextureIdentity& operator=(const RetailTextureIdentity&)=delete;
    using Key=std::array<uint32_t,6>; // physical address, bytes, width, height, format, mips
    template<class Generation>
    std::pair<uint32_t,uint32_t> identify(const Key& key,const uint8_t* bytes,Generation generation,uint64_t scope=0,uint32_t slot=UINT32_MAX) {
        if(!bytes || !key[1])throw std::runtime_error("Empty native texture identity");
        ++queries;
        // Texture resolution has no attribute index. Give it a separate
        // bank indexed by cache line and always compare the complete key.
        auto& hit=entry_hits_[slot==UINT32_MAX ? 32+((key[0]>>5)&31) : slot&31];
        if (!hit || hit->first!=key) hit=&*entries_.try_emplace(key).first;
        auto& entry=hit->second;
        const bool scoped=scope && entry.scope==scope;
        uint64_t epoch=entry.epoch;
        const bool valid=scoped ? entry.valid : generation(&epoch);
        bool same=entry.id && (scoped || (valid && entry.valid && epoch==entry.epoch));
        if(same) {
            if(scoped)++scope_hits;
            skipped_bytes+=key[1];
#if GCNLLR_GPU_RESOURCE_EPOCHS && GCNLLR_SHADER_VALIDATION
            static const bool verify=std::getenv("GCNLLR_VERIFY_GPU_RESOURCES")!=nullptr;
            if(verify) {
                ++verified;
                if(entry.snapshot.size()!=key[1] || std::memcmp(entry.snapshot.data(),bytes,key[1]))
                    throw std::runtime_error("Stale GX resource at "+std::to_string(key[0]));
            }
#endif
        } else if(entry.id && entry.snapshot.size()==key[1]) {
            compared_bytes+=key[1];
            ++comparisons;
            if(entry.valid && valid)++refreshes;
            same=!std::memcmp(entry.snapshot.data(),bytes,key[1]);
        }
        entry.scope=scope;entry.epoch=epoch;entry.valid=valid;
        if(same)++reused;
        if(!same) {
            if(!entry.id || entry.version==UINT32_MAX) {
                if(next_id_==UINT32_MAX)throw std::runtime_error("Native texture identities exhausted");
                entry.id=++next_id_;entry.version=0;
            }
            ++entry.version;
#if !GCNLLR_GPU_RESOURCE_EPOCHS
            if(valid)entry.snapshot.clear();else
#endif
            entry.snapshot.assign(bytes,bytes+key[1]);
        }
        return {entry.id,entry.version};
    }
    // Indexed draws reference prefixes of the same array. Extending a verified
    // prefix preserves its identity. Aurora checks the GPU upload length before
    // using it. A mutation in previously seen bytes invalidates old uploads.
    using ArrayEpoch=uint64_t (*)(uint32_t address,uint32_t bytes);
    std::pair<uint32_t,uint32_t> array_prefix(uint32_t address,const uint8_t* data,uint32_t size,uint64_t scope,uint32_t slot=0,ArrayEpoch epoch_for=nullptr) {
        if (!data || !size) throw std::runtime_error("Invalid native vertex array span");
        ++queries;
        auto& hit=array_hits_[slot&31];
        if (!hit || hit->first!=address) hit=&*arrays_.try_emplace(address).first;
        auto& entry=hit->second;
        // Check the exact prefix already verified, even when the new draw
        // only uses a fraction of it. An epoch query never reads the tail.
        // A write, a pending copy or an unavailable observer invalidates
        // that proof. Only compare or copy bytes used by the actual draw.
        if (!scope || entry.scope!=scope) {
            entry.scope=scope;
            if (!scope || !entry.epoch || !epoch_for ||
                epoch_for(address,entry.verified)!=entry.epoch)
                entry.verified=0;
        }
        skipped_bytes+=std::min(size,entry.verified);
        if (size<=entry.verified) {
            ++scope_hits;
            ++reused;
            return {entry.id,entry.version};
        }
        const auto known=std::min<size_t>(entry.snapshot.size(),size);
        const auto first=entry.verified;
        if(first<known){++comparisons;compared_bytes+=known-first;}
        const bool changed=first<known && std::memcmp(entry.snapshot.data()+first,data+first,known-first);
        if (changed) std::memcpy(entry.snapshot.data()+first,data+first,known-first);
        if (known<size) entry.snapshot.insert(entry.snapshot.end(),data+known,data+size);
        if (!entry.id || (changed && entry.version==UINT32_MAX)) {
            if (next_id_==UINT32_MAX) throw std::runtime_error("Native vertex array identities exhausted");
            entry.id=++next_id_;
            entry.version=1;
        } else if (changed) {
            ++entry.version;
        } else {
            ++reused;
        }
        entry.verified=size;
        entry.epoch=scope && epoch_for ? epoch_for(address,size) : 0;
        return {entry.id,entry.version};
    }
    void clear() {
        entry_hits_.fill(nullptr);
        array_hits_.fill(nullptr);
        entries_.clear();
        arrays_.clear(); // ids are never reused within this host lifetime
    }
    uint64_t queries{},reused{},scope_hits{},comparisons{},refreshes{};
    uint64_t compared_bytes{},skipped_bytes{},verified{};
private:
    struct Entry {uint32_t id{},version{};uint64_t epoch{},scope{};bool valid{};std::vector<uint8_t> snapshot;};
    struct Array {uint32_t id{},version{},verified{};uint64_t scope{},epoch{};std::vector<uint8_t> snapshot;};
    struct KeyHash {
        size_t operator()(const Key& key) const noexcept {
            size_t h=key[0];
            for(size_t i=1;i<key.size();++i) h^=key[i]+0x9e3779b9u+(h<<6)+(h>>2);
            return h;
        }
    };
    // Rehash preserves pointers to elements, but invalidates iterators.
    using Entries=std::unordered_map<Key,Entry,KeyHash>;
    using Arrays=std::unordered_map<uint32_t,Array>;
    Entries entries_;
    Arrays arrays_;
    std::array<Entries::value_type*,64> entry_hits_{};
    std::array<Arrays::value_type*,32> array_hits_{};
    uint32_t next_id_=0x40000000u;
};
}
