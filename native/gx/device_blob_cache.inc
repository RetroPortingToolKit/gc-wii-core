// SPDX-License-Identifier: MIT
// Included in the adapted webgpu cache namespace. Dawn's size/data probes
// share one decoded memory value; callbacks never perform a database write.
namespace {
using DeviceBlob=std::vector<uint8_t>;
struct BlobEntry {std::shared_ptr<DeviceBlob> bytes;uint64_t used;};
struct BlobWrite {XXH128_hash_t key;std::shared_ptr<DeviceBlob> bytes;};
std::mutex blob_mutex;
std::condition_variable blob_ready;
std::unordered_map<std::string,BlobEntry> blob_memory;
std::deque<BlobWrite> blob_writes;
size_t blob_bytes{},blob_write_bytes{};
uint64_t blob_serial{},blob_memory_hits{},blob_sqlite_hits{},blob_misses{},blob_stores{},blob_dropped{},blob_persisted{};
uint64_t blob_oversize_loads{},blob_oversize_stores{};
bool blob_stop{},blob_prune{};
constexpr size_t BlobMemoryLimit=128u*1024u*1024u,BlobWriteLimit=64u*1024u*1024u,BlobEntries=8192;
void stop_blob_writer();
struct BlobThread {std::thread value;~BlobThread(){stop_blob_writer();}} blob_thread;

void remember_blob(const std::string& key,const std::shared_ptr<DeviceBlob>& bytes) {
    if(bytes->size()>BlobMemoryLimit)return;
    if(auto found=blob_memory.find(key);found!=blob_memory.end()) {
        blob_bytes-=found->second.bytes->size();blob_memory.erase(found);
    }
    while(!blob_memory.empty() && (blob_bytes+bytes->size()>BlobMemoryLimit || blob_memory.size()>=BlobEntries)) {
        auto oldest=std::min_element(blob_memory.begin(),blob_memory.end(),
            [](const auto& a,const auto& b){return a.second.used<b.second.used;});
        blob_bytes-=oldest->second.bytes->size();blob_memory.erase(oldest);
    }
    blob_memory.emplace(key,BlobEntry{bytes,++blob_serial});blob_bytes+=bytes->size();
}

std::shared_ptr<DeviceBlob> read_device_blob(const XXH128_hash_t& hash) {
    std::lock_guard lock(cache_mutex);
    if(!cache_init())return {};
    struct Reset {~Reset(){sqlite3_reset(load_stmt);sqlite3_clear_bindings(load_stmt);}} reset;
    if(sqlite3_bind_blob(load_stmt,1,&hash,sizeof(hash),SQLITE_TRANSIENT)!=SQLITE_OK)return {};
    std::shared_ptr<DeviceBlob> result;
    if(sqlite3_step(load_stmt)==SQLITE_ROW) {
        const auto size=sqlite3_column_int64(load_stmt,1);
        const auto stored=sqlite3_column_bytes(load_stmt,0);
        const auto* data=sqlite3_column_blob(load_stmt,0);
        if(size>=0 && uint64_t(size)<=BlobMemoryLimit && stored>=0 && (data || !stored)) {
            result=std::make_shared<DeviceBlob>(size_t(size));
            if(sqlite3_column_int(load_stmt,2)) {
#if defined(AURORA_CACHE_USE_ZSTD)
                const auto decoded=ZSTD_decompress(result->data(),result->size(),data,size_t(stored));
                if(ZSTD_isError(decoded) || decoded!=result->size())result.reset();
#else
                result.reset();
#endif
            } else if(size!=stored)result.reset();
            else if(size)std::memcpy(result->data(),data,size_t(size));
        }
    }
    if(result)cache_keys_used.push_back(hash);
    return result;
}

// A row as stored: the key hash and the value, compressed when that is smaller.
struct EncodedBlob {
    XXH128_hash_t key;
    std::shared_ptr<DeviceBlob> raw;
    std::vector<uint8_t> packed;
    bool compressed{};
};
EncodedBlob encode_device_blob(const BlobWrite& write) {
    EncodedBlob blob{write.key,write.bytes,{},false};
#if defined(AURORA_CACHE_USE_ZSTD)
    const auto bound=ZSTD_compressBound(write.bytes->size());
    if(!ZSTD_isError(bound)) {
        blob.packed.resize(bound);
        const auto packed=ZSTD_compress(blob.packed.data(),blob.packed.size(),write.bytes->data(),write.bytes->size(),0);
        if(!ZSTD_isError(packed) && packed<write.bytes->size()) {
            blob.packed.resize(packed);blob.compressed=true;
        } else {
            blob.packed.clear();
        }
    }
#endif
    return blob;
}
// Caller holds cache_mutex inside an open transaction.
bool write_device_blob(const EncodedBlob& blob) {
    struct Reset {~Reset(){sqlite3_reset(store_stmt);sqlite3_clear_bindings(store_stmt);}} reset;
    static const uint8_t empty{};
    const void* value=blob.compressed ? blob.packed.data() : blob.raw->data();
    const size_t bytes=blob.compressed ? blob.packed.size() : blob.raw->size();
    // A null pointer binds SQL NULL, which the NOT NULL value column rejects.
    if(!value)value=&empty;
    if(sqlite3_bind_blob64(store_stmt,1,&blob.key,sizeof(blob.key),SQLITE_TRANSIENT)!=SQLITE_OK ||
       sqlite3_bind_blob64(store_stmt,2,value,bytes,SQLITE_STATIC)!=SQLITE_OK ||
       sqlite3_bind_int64(store_stmt,3,static_cast<sqlite3_int64>(blob.raw->size()))!=SQLITE_OK ||
       sqlite3_bind_int(store_stmt,4,blob.compressed ? 1 : 0)!=SQLITE_OK)return false;
    if(sqlite3_step(store_stmt)!=SQLITE_DONE) {
        Log.error("Failed to insert row: {}",sqlite3_errmsg(db));
        return false;
    }
    return true;
}

// Compression runs outside cache_mutex; the lock covers only the transaction,
// so a load on another thread waits for SQLite work, never for ZSTD.
void device_blob_writer() {
    gcnllr::WorkerClocks::Member observation(gcnllr::blob_writer);
    for(;;) {
        std::deque<BlobWrite> batch;
        {
            std::unique_lock lock(blob_mutex);
            blob_ready.wait(lock,[]{return blob_stop || !blob_writes.empty();});
            if(blob_stop && blob_writes.empty())return;
            batch.swap(blob_writes);blob_write_bytes=0;
        }
        size_t committed=0;
        try {
            std::vector<EncodedBlob> encoded;
            encoded.reserve(batch.size());
            for(const auto& write:batch)encoded.push_back(encode_device_blob(write));
            std::vector<XXH128_hash_t> written;
            written.reserve(encoded.size());
            std::lock_guard lock(cache_mutex);
            if(cache_init()) {
                sqlite::Transaction transaction(db,Log,true);
                if(transaction) {
                    for(const auto& blob:encoded)
                        if(write_device_blob(blob))written.push_back(blob.key);
                    transaction.commit();
                    if(!transaction) {
                        committed=written.size();
                        cache_keys_used.insert(cache_keys_used.end(),written.begin(),written.end());
                    }
                }
            }
        } catch(const std::exception& error) {
            Log.warn("Device cache batch was not saved: {}",error.what());
        } catch(...) {
            Log.warn("Device cache batch was not saved");
        }
        std::lock_guard lock(blob_mutex);
        blob_persisted+=committed;blob_dropped+=batch.size()-committed;
    }
}
void ensure_blob_writer() {
    if(!blob_thread.value.joinable()) {blob_stop=false;blob_thread.value=std::thread(device_blob_writer);}
}
void stop_blob_writer() {
    {
        std::lock_guard lock(blob_mutex);blob_stop=true;
    }
    blob_ready.notify_all();
    if(blob_thread.value.joinable())blob_thread.value.join();
}
}

size_t load_from_cache(const void* key,size_t keySize,void* value,size_t valueSize,void*) {
    if(!key)return 0;
    try {
        // Match the persisted identity. Large driver keys stay transient.
        const auto hash=XXH128(key,keySize,0);
        const std::string name(reinterpret_cast<const char*>(&hash),sizeof(hash));
        std::shared_ptr<DeviceBlob> bytes;
        {
            std::lock_guard lock(blob_mutex);
            if(auto found=blob_memory.find(name);found!=blob_memory.end()) {
                bytes=found->second.bytes;found->second.used=++blob_serial;++blob_memory_hits;
            }
        }
        if(!bytes) {
            bytes=read_device_blob(hash);
            std::lock_guard lock(blob_mutex);
            if(bytes){++blob_sqlite_hits;remember_blob(name,bytes);}else ++blob_misses;
        }
        if(!bytes)return 0;
        if(value && valueSize==bytes->size() && valueSize)std::memcpy(value,bytes->data(),valueSize);
        return bytes->size();
    } catch(...) {return 0;}
}
void store_to_cache(const void* key,size_t keySize,const void* value,size_t valueSize,void*) {
    if(!key || (!value && valueSize))return;
    if(valueSize>BlobMemoryLimit) {std::lock_guard lock(blob_mutex);++blob_oversize_stores;return;}
    try {
        const auto hash=XXH128(key,keySize,0);
        const std::string name(reinterpret_cast<const char*>(&hash),sizeof(hash));
        auto bytes=std::make_shared<DeviceBlob>(valueSize);
        if(valueSize)std::memcpy(bytes->data(),value,valueSize);
        {
            std::lock_guard lock(blob_mutex);++blob_stores;remember_blob(name,bytes);
            if(blob_write_bytes+valueSize>BlobWriteLimit || blob_writes.size()>=BlobEntries) {++blob_dropped;return;}
            blob_write_bytes+=valueSize;blob_writes.push_back({hash,std::move(bytes)});
            ensure_blob_writer();
        }
        blob_ready.notify_one();
    } catch(...) {std::lock_guard lock(blob_mutex);++blob_dropped;}
}
namespace {
// A prune request is persisted beside the database until a prune has run, so
// an exit that skips cache_shutdown (crash, kill) leaves the prune owed.
std::filesystem::path prune_owed_marker() {
    auto path=cache_path();
    path+=".prune-owed";
    return path;
}
bool prune_owed() noexcept {
    std::error_code error;
    return std::filesystem::exists(prune_owed_marker(),error);
}
void set_prune_owed(bool owed) noexcept {
    try {
        const auto path=prune_owed_marker();
        std::error_code error;
        if(!owed) {std::filesystem::remove(path,error);return;}
        if(std::filesystem::exists(path,error))return;
        std::filesystem::create_directories(path.parent_path(),error);
        std::ofstream marker(path,std::ios::binary);
        if(!marker)Log.warn("Cannot record the owed device cache prune: {}",path.string());
    } catch(...) {}
}
// Holds cache_mutex (never blob_mutex) for the whole prune transaction and any VACUUM
// (prune_device_blobs): device blob loads and the batched writer wait for it.
void run_device_prune() {
    gcnllr::hitch::Span span(GCN_HITCH_CACHE_PRUNE);
    prune_device_blobs();
}
bool blob_prune_checked{};
}

// Called once graphics preparation has created every recipe pipeline, so every
// device blob they use is marked used, and before the game draws. A prune owed
// by an earlier session that never reached cache_shutdown runs here, while the
// compile workers are idle and before play; this session's prune runs at
// shutdown, never during play. The marker stays set until that prune runs.
void cache_prune() {
    bool owed=false;
    {
        std::lock_guard lock(blob_mutex);
        if(!blob_prune_checked) {blob_prune_checked=true;owed=prune_owed();}
        blob_prune=true;
    }
    if(owed) {
        Log.info("Running the device cache prune an earlier session left owed");
        run_device_prune();
    }
    set_prune_owed(true);
}
void cache_shutdown() {
    stop_blob_writer();
    bool prune=false;
    {
        std::lock_guard lock(blob_mutex);prune=blob_prune;blob_prune=false;
    }
    if(prune) {
        run_device_prune();
        set_prune_owed(false);
    }
    Log.info("Device cache: memory_hits={} sqlite_hits={} misses={} stores={} persisted={} dropped={} oversize_loads={} oversize_stores={}",
        blob_memory_hits,blob_sqlite_hits,blob_misses,blob_stores,blob_persisted,blob_dropped,
        blob_oversize_loads,blob_oversize_stores);
    shutdown_device_blobs();
    std::lock_guard lock(blob_mutex);blob_memory.clear();blob_writes.clear();blob_bytes=blob_write_bytes=0;
    blob_memory_hits=blob_sqlite_hits=blob_misses=blob_stores=blob_dropped=blob_persisted=blob_serial=0;
    blob_oversize_loads=blob_oversize_stores=0;
    blob_prune_checked=false;
}
