// The worker only uses the D3D device. Context commands, LRU mutation and
// resource binding stay on the render thread. A busy worker never drops a
// sprite. A cache miss can still use its original, individual PNG.
#include "d3d11_renderer.h"
#include "bvn/gfx.hpp"
#include "io/load_profile.hpp"
#include "decode_image.hpp"
#include "bvn/texture_cache.hpp"
#include "io/timeline_prefetch.hpp"
#include "atlas_queue.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <thread>
#include "premultiply_upload.hpp"

namespace {
using Page = std::shared_ptr<const bvn::TexturePage>;
bool traceTimeline() {
    static const bool active=std::getenv("BVN_TIMELINE_TRACE")!=nullptr;
    return active;
}
using Texture = ComPtr<ID3D11ShaderResourceView>;
Texture upload(ID3D11Device* device, unsigned w, unsigned h, const uint8_t* pixels) {
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w; td.Height = h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sub = {pixels, w * 4, 0};
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(device->CreateTexture2D(&td, &sub, &tex))) return nullptr;
    Texture srv;
    if (FAILED(device->CreateShaderResourceView(tex.Get(), nullptr, &srv))) return nullptr;
    return srv;
}

Texture createPage(ID3D11Device* dev, const Page& page, double& decodeMs, double& uploadMs) {
    bvn::LoadProfile clock(true);
    const auto& plan=page->transfer;
    const auto& source=plan ? plan->original : page;
    auto data = source->read(bvn::TexturePage::Use::Upload);
    if (!data) return {};
    // Keep one staging area per uploader, bounded by a standard atlas
    // page. An exceptional full-screen image must not grow every worker's
    // long-lived memory. No staging pointer survives CreateTexture2D.
    struct Scratch { std::unique_ptr<uint8_t[]> bytes; size_t size=0; };
    static thread_local Scratch worker;
    Scratch once;
    const size_t bytes=size_t(page->width)*page->height*4;
    auto& scratch=bytes<=1536u*1536*4 ? worker : once;
    if (scratch.size<bytes) {
        scratch.bytes.reset(new uint8_t[bytes]);
        scratch.size=bytes;
    }
    if (!plan) bvn::premultiplyUpload(data->data(),scratch.bytes.get(),bytes/4);
    else {
        // Padding is included in each copy. Clear unused space between
        // shelves. Never upload bytes left behind by another page.
        auto* dst=scratch.bytes.get();
        std::memset(dst,0,bytes);
        for (const auto& r:plan->copies) {
            for (unsigned y=0;y<r.h;++y)
                bvn::premultiplyUpload(data->data()+4*((r.y+y)*source->width+r.x),
                                       dst+4*((r.dy+y)*page->width+r.dx),r.w);
        }
    }
    decodeMs += clock.lap();
    auto view = upload(dev,page->width,page->height,scratch.bytes.get());
    uploadMs += clock.lap();
    return view;
}
}

D3DRenderer::Texture D3DRenderer::uploadRGBA(unsigned w, unsigned h, const uint8_t* pixels) {
    return upload(device_.Get(),w,h,pixels);
}

struct D3DRenderer::Uploads {
    ComPtr<ID3D11Device> device;
    struct Image {
        std::string key;
        std::shared_ptr<const std::vector<uint8_t>> bytes;
        size_t estimate=0;
        bool priority=false;
    };
    struct Ready { std::string key; Texture srv; size_t bytes; Page page; };
    std::mutex lock;
    std::condition_variable signal;
    bvn::AtlasPageQueue pages;
    std::deque<Image> images;
    std::deque<Ready> done;
    std::atomic<bool> completed{false};
    bool closing=false;
    unsigned working=0;
    std::thread worker,streamer;
    explicit Uploads(ID3D11Device* d) : device(d), worker([this] { run(false); }) {}

    // Large, multi-page attacks can issue several independent requests
    // at the same frame. Never let one long decode serialize all of them.
    // Keep the completion limit shared and leave single-core hosts alone.
    void allowParallelPages() {
        if (streamer.joinable() || std::thread::hardware_concurrency()<6 ||
            std::getenv("BVN_SINGLE_ATLAS_WORKER")) return;
        try {
            streamer=std::thread([this]{run(true);});
        } catch (const std::system_error&) {
            // The primary worker remains available on resource exhaustion.
        }
    }
    ~Uploads() {
        {
            std::lock_guard<std::mutex> guard(lock);
            closing=true;
        }
        signal.notify_all();
        worker.join();
        if (streamer.joinable()) streamer.join();
    }
    void request(const Page& page,bvn::AtlasPageQueue::Priority urgency) {
        std::lock_guard<std::mutex> guard(lock);
        pages.request(page,urgency);
        signal.notify_all();
    }
    void expect(const std::vector<Page>& hints) {
        std::lock_guard<std::mutex> guard(lock);
        pages.expect(hints);
        if (!pages.empty() || !images.empty()) signal.notify_all();
    }
    void request(Image job) {
        std::lock_guard<std::mutex> guard(lock);
        if (!pages.pending.insert(job.key).second) {
            if (!job.priority) return;
            auto it=std::find_if(images.begin(),images.end(),[&](const Image& i){return i.key==job.key;});
            if (it==images.end() || it->priority) return;
            images.erase(it);
        } else if (images.size()>=(job.priority ? 2048u : 1984u)) {
            pages.pending.erase(job.key);
            return;
        }
        if (job.priority) images.push_front(std::move(job));
        else images.push_back(std::move(job));
        signal.notify_all();
    }
    // Claim a scheduled page for the foreground, or adopt the exact view
    // that a worker is already producing. The worker never uses the immediate
    // context. Waiting here must not hold the queue lock while it publishes.
    Texture claim(const std::string& key,size_t* imageBytes=nullptr) {
        std::unique_lock guard(lock);
        if (!pages.pending.count(key)) return {};
        if (imageBytes) {
            auto it=std::find_if(images.begin(),images.end(),[&](const Image& i){return i.key==key;});
            if (it!=images.end()) {
                images.erase(it);
                pages.pending.erase(key);
                return {};
            }
        } else pages.cancel(key);
        if (!pages.pending.count(key)) {
            if (!images.empty()) signal.notify_all();
            return {}; // queued only, decode on demand
        }
        auto match=[&](const Ready& item) { return bool(item.page)==!imageBytes && item.key==key; };
        // A worker may have completed after beginFrame drained the queue.
        // Never wait for unrelated speculative pages or a stalled device.
        signal.wait_for(guard,std::chrono::milliseconds(16),[&] {
            return closing || std::any_of(done.begin(),done.end(),match);
        });
        auto it=std::find_if(done.begin(),done.end(),match);
        if (it==done.end()) return {};
        if (imageBytes) *imageBytes=it->bytes;
        auto view=std::move(it->srv);
        done.erase(it);
        pages.pending.erase(key);
        completed=!done.empty();
        guard.unlock();
        signal.notify_all();
        return view;
    }
    void run(bool pagesOnly) {
        struct WorkerCom {
            HRESULT init=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
            ~WorkerCom() { if (SUCCEEDED(init)) CoUninitialize(); }
        } com;
        ComPtr<IWICImagingFactory> factory;
        for (;;) {
            Page page;
            Image image;
            {
                std::unique_lock<std::mutex> guard(lock);
                signal.wait(guard,[this,pagesOnly]{
                    return closing || (!pages.empty() && done.size()+working<4) ||
                           (!pagesOnly && pages.empty() && !images.empty() && done.size()+working<12);
                });
                if (closing) return;
                ++working;
                if (!pages.empty() && (pagesOnly || images.empty() || !images.front().priority))
                    page=pages.take();
                else {
                    image=std::move(images.front());
                    images.pop_front();
                }
            }
            Texture view;
            if (page) {
                double decode=0,uploadMs=0;
                view=createPage(device.Get(),page,decode,uploadMs);
                if (traceTimeline()) {
                    const auto& src=page->transfer ? page->transfer->original : page;
                    std::printf("[atlas-job] page=%s decode=%.3f upload=%.3f bytes=%u original=%u\n",
                                page->key.c_str(),decode,uploadMs,page->width*page->height*4,
                                src->width*src->height*4);
                }
            } else {
                // No script callbacks, display-list reads or context access
                // from this worker. A failed hint leaves loadImage available.
                if (!factory && SUCCEEDED(com.init))
                    CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&factory));
                UINT w=0,h=0;
                std::vector<uint8_t> pixels;
                std::vector<uint8_t> bundled;
                auto* source=image.bytes.get();
                if (!source && bvn::readBundledTexture(image.key,bundled)) source=&bundled;
                if (bvn::decodePrgba(factory.Get(),image.key,source,w,h,pixels,image.estimate)) {
                    view=upload(device.Get(),w,h,pixels.data());
                    image.estimate=pixels.size();
                }
            }
            std::lock_guard<std::mutex> guard(lock);
            --working;
            if (page) done.push_back({page->key,std::move(view),size_t(page->width)*page->height*4,page});
            else done.push_back({std::move(image.key),std::move(view),image.estimate,{}});
            completed=true;
            signal.notify_all();
        }
    }
};

void D3DRenderer::prefetchImage(const std::string& key,
        std::shared_ptr<const std::vector<uint8_t>> bytes,size_t estimate,bool priority) {
    if (!device_ || !bytes || !estimate || estimate>(24u<<20) || key.empty() ||
        textures_.count(key) || std::getenv("BVN_SYNC_IMAGES")) return;
    if (!uploads_) uploads_=std::make_shared<Uploads>(device_.Get());
    uploads_->request({key,std::move(bytes),estimate,priority});
}

ID3D11ShaderResourceView* D3DRenderer::claimImage(const std::string& key) {
    size_t bytes=0;
    bvn::LoadProfile timer(true);
    auto view=uploads_->claim(key,&bytes);
    stats.decode+=timer.lap();
    return view ? remember(key,std::move(view),bytes) : nullptr;
}

bool D3DRenderer::prefetch(const bvn::GfxPack& pack,LoadBudget* loading) {
    if (!device_ || std::getenv("BVN_SYNC_ATLAS")) return false;
    if (!uploads_) uploads_=std::make_shared<Uploads>(device_.Get());
    // Dense pages include idle poses. The less dense sheets contain the
    // large attack graphics, which should load during the round transition.
    struct Use {
        Page page;
        int shapeCount=0, bitmapCount=0;
        int priority() const { return shapeCount ? shapeCount : bitmapCount; }
    };
    std::map<std::string,Use> perPage;
    // BitmapData linkage can be the only way a SWF exports its artwork.
    // Count shape placements first, without counting their backing bitmaps
    // twice. Queue bitmap-only pages as well (including portrait libraries).
    std::set<std::string> requested;
    // A desktop export can have no BVT pages. Warm only registered movies
    // on the upload worker. Keep larger attack art ahead of small poses.
    const bool standalone=!loading && pack.dir.find("gfxpack_doc_")!=std::string::npos &&
                          !std::getenv("BVN_NO_MATCH_PREFETCH");
    size_t imageBudget=standalone ? std::min<size_t>(textureBudget_/4,256u<<20) : 0;
    const bool warmImages=(standalone || (loading && (loading->png || loading->largePng))) &&
                          !std::getenv("BVN_SYNC_IMAGES");
    std::vector<Uploads::Image> hints;
    for (auto* images:{&pack.shapes,&pack.bitmaps}) {
        for (auto& [id,shape]:*images) {
            const auto& p=shape.region.displayPage();
            if (!p && warmImages && !shape.tex.empty() &&
                shape.w>0 && shape.h>0 && shape.w<=16384 && shape.h<=16384) {
                const auto bytes=size_t(shape.w)*shape.h*4;
                if (bytes>0 && bytes<=(24u<<20) && (standalone || bytes>=(512u<<10))) {
                    auto key=pack.dir+"/"+shape.tex;
                    if (!textures_.count(key) && requested.insert(key).second)
                        hints.push_back({std::move(key),{},bytes,false});
                }
            }
            if (!p || failedPages_.count(p->key) || textures_.count(p->key)) continue;
            auto& use=perPage[p->key];
            use.page=p;
            if (images==&pack.shapes) ++use.shapeCount;
            else ++use.bitmapCount;
        }
    }
    std::stable_sort(hints.begin(),hints.end(),[](const auto& l,const auto& r) {
        return l.estimate>r.estimate;
    });
    for (auto& hint:hints) {
        if (loading) {
            if (!loading->reserveImage(hint.estimate)) continue;
            hint.priority=true;
        } else {
            if (hint.estimate>imageBudget) continue;
            imageBudget-=hint.estimate;
        }
        uploads_->request(std::move(hint));
    }
    std::vector<Use> pages;
    for (auto& [id,use]:perPage) pages.push_back(use);
    std::stable_sort(pages.begin(),pages.end(),[](const auto& a,const auto& b){
        return a.priority()>b.priority();
    });
    // A single very large archive can otherwise evict shared atlases during
    // the round transition, before either player's first action. Leave space
    // for other packs and for the moving window of predicted placements.
    const bool large=!pages.empty() && pages.front().page->archiveBytes>textureBudget_/2;
    if (large) uploads_->allowParallelPages();
    size_t budget=std::min<size_t>(textureBudget_/(large ? 3 : 2),512u<<20);
    // A large movie can spend an entire round using only its idle cells.
    // Prime its dense sheets, then let actual playing clips pull the rest.
    // Keep the original path for small packs and non-streaming setups.
    const bool adaptive=pages.size()>8 && !std::getenv("BVN_NO_TIMELINE_PREFETCH") &&
                        !std::getenv("BVN_NO_ADAPTIVE_WARMUP");
    if (loading) {
        budget=std::min(loading->remaining,loading->perPack);
        if (adaptive && budget && pages.size()>4) {
            uploads_->allowParallelPages();
            // Keep the dense sheets first. A single sparse cut-in may cost
            // more to inflate than an entire set of idle poses. Give such
            // pages time to finish before the first action can request one.
            auto cost=[](const Use& use) {
                const auto& p=use.page->transfer?use.page->transfer->original:use.page;
                return uint64_t(p->bytes)*3+uint64_t(p->width)*p->height;
            };
            std::stable_sort(pages.begin()+4,pages.end(),[&](const Use& l,const Use& r){
                return cost(l)>cost(r);
            });
        }
    } else if (adaptive) budget=std::min<size_t>(budget,96u<<20);
    unsigned scheduled=0;
    // Avoid starving a new stage, portrait library or second player's
    // starting poses behind dozens of large, sparsely used effect sheets.
    // The high-priority prefix is bounded per pack and still asynchronous.
    std::vector<Page> first;
    bool streaming=false;
    for (auto& entry:pages) {
        auto& p=entry.page;
        // Limit initial I/O by decoded source size even for compact GPU pages.
        const auto& src=p->transfer ? p->transfer->original : p;
        size_t bytes=size_t(src->width)*src->height*4;
        if (bytes>budget || (!loading && adaptive && scheduled>=4 && entry.priority()<32)) {
            streaming=true;
            continue;
        }
        ++scheduled;
        if (first.size()<2 || pages.size()<=5) first.push_back(p);
        else uploads_->request(p,bvn::AtlasPageQueue::Priority::Background);
        budget-=bytes;
        if (loading) loading->remaining-=bytes;
    }
    for (auto i=first.rbegin(); i!=first.rend(); ++i) uploads_->request(*i,bvn::AtlasPageQueue::Priority::Initial);
    return streaming;
}

void D3DRenderer::prefetchTimeline(const bvn::TimelinePrefetch& forecast) {
    if (!uploads_ || !device_) return;
    size_t budget=std::min<size_t>(textureBudget_/4,384u<<20);
    bvn::TimelinePrefetch::TransferBudget transfer;
    std::vector<Page> pages;
    for (auto& entry:forecast.hints) {
        const auto& page=entry.page;
        const size_t bytes=size_t(page->width)*page->height*4;
        if (bytes>budget || failedPages_.count(page->key)) continue;
        // Count existing pages as part of the window to avoid ping-pong
        // between the worker and the GPU's LRU under memory pressure.
        budget-=bytes;
        if (auto hit=textures_.find(page->key);hit!=textures_.end()) {
            // Do not discard an imminent hit while accepting read-ahead
            // for later frames. This window is already capped above.
            if (entry.distance<=8) touchTexture(hit->second);
        } else {
            if (!transfer.accept(bytes,entry.distance)) break;
            pages.push_back(page);
            if (traceTimeline()) std::printf("[atlas-hint] eta=%d page=%s\n",entry.distance,page->key.c_str());
        }
        if (pages.size()>=32) break;
    }
    uploads_->expect(pages);
}

// Called at a loading boundary only. Never wait inside normal gameplay.
// Drain the bounded completion queue while the worker is producing pages.
bool D3DRenderer::waitForUploads() {
    if (!uploads_) return true;
    auto& jobs=*uploads_;
    for (;;) {
        receiveUploads();
        std::unique_lock<std::mutex> guard(jobs.lock);
        if (jobs.pages.pending.empty()) return true;
        if (!jobs.signal.wait_for(guard,std::chrono::seconds(10),[&]{
            return jobs.closing || !jobs.done.empty();
        }) || jobs.closing) return false;
    }
}

void D3DRenderer::countAtlas(const bvn::TexturePage& page) {
    const auto& src=page.transfer ? *page.transfer->original : page;
    ++atlasTraffic_.pages;
    if (page.transfer) ++atlasTraffic_.compactPages;
    atlasTraffic_.sourceBytes+=uint64_t(src.width)*src.height*4;
    atlasTraffic_.payloadBytes+=uint64_t(page.width)*page.height*4;
}

void D3DRenderer::receiveUploads() {
    if (!uploads_ || !uploads_->completed) return;
    std::deque<Uploads::Ready> completed;
    {
        std::lock_guard<std::mutex> guard(uploads_->lock);
        completed.swap(uploads_->done);
        for (auto& entry:completed) uploads_->pages.pending.erase(entry.key);
        uploads_->completed=false;
    }
    uploads_->signal.notify_all();
    for (auto& entry:completed) {
        if (std::getenv("BVN_TEXTURE_TRACE"))
            printf("[texture] ready=%s ok=%d resident=%zu budget=%zu\n",entry.key.c_str(),int(bool(entry.srv)),
                   textureBytes_>>20,textureBudget_>>20);
        if (!entry.srv) {
            if (entry.page) failedPages_.insert(entry.key);
        } else if (!textures_.count(entry.key)) {
            if (entry.page) countAtlas(*entry.page);
            const auto total=entry.page ? entry.page->archiveBytes : 0;
            remember(entry.key,std::move(entry.srv),entry.bytes,total && total<=textureBudget_/2);
        }
    }
}
ComPtr<ID3D11ShaderResourceView> D3DRenderer::residentAtlas(const bvn::TexturePage& page) {
    auto it=textures_.find(page.key);
    if (it==textures_.end()) return {};
    touchTexture(it->second);
    return it->second.srv;
}
ID3D11ShaderResourceView* D3DRenderer::loadRegion(const bvn::TextureRegion& region) {
    const auto& page=region.page;
    const auto& preferred=region.displayPage();
    // A color offset, destination-in blend, or mask needs untrimmed UVs.
    // Premultiplied transparent pixels are exactly zero. Restore them on
    // the GPU from the compact page without another CPU decode or upload.
    if (page && preferred && page!=preferred && preferred->transfer &&
        preferred->transfer->original==page) {
        if (auto it=textures_.find(page->key);it!=textures_.end()) {
            touchTexture(it->second);
            return it->second.srv.Get();
        }
        const auto key=preferred->key+"/expanded";
        if (auto it=textures_.find(key);it!=textures_.end()) {
            touchTexture(it->second);
            return it->second.srv.Get();
        }
        if (auto compact=residentAtlas(*preferred)) {
            ComPtr<ID3D11Resource> source;
            compact->GetResource(&source);
            D3D11_TEXTURE2D_DESC td{};
            td.Width=page->width; td.Height=page->height;
            td.ArraySize=td.MipLevels=td.SampleDesc.Count=1;
            td.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
            td.Usage=D3D11_USAGE_DEFAULT;
            td.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> expanded;
            ComPtr<ID3D11RenderTargetView> target;
            Texture view;
            if (SUCCEEDED(device_->CreateTexture2D(&td,nullptr,&expanded)) &&
                SUCCEEDED(device_->CreateRenderTargetView(expanded.Get(),nullptr,&target)) &&
                SUCCEEDED(device_->CreateShaderResourceView(expanded.Get(),nullptr,&view))) {
                const float clear[4]{};
                ctx_->ClearRenderTargetView(target.Get(),clear);
                for (const auto& c:preferred->transfer->copies) {
                    D3D11_BOX box{c.dx,c.dy,0,UINT(c.dx+c.w),UINT(c.dy+c.h),1};
                    ctx_->CopySubresourceRegion(expanded.Get(),0,c.x,c.y,0,source.Get(),0,&box);
                }
                ++atlasTraffic_.expanded;
                if (traceTimeline()) std::printf("[atlas-expand] page=%s\n",page->key.c_str());
                return remember(key,std::move(view),size_t(page->width)*page->height*4);
            }
        }
    }
    return loadAtlas(page);
}

ID3D11ShaderResourceView* D3DRenderer::loadAtlas(const Page& page) {
    if (!page || !device_) return nullptr;
    auto cached=textures_.find(page->key);
    if (cached!=textures_.end()) {
        touchTexture(cached->second);
        return cached->second.srv.Get();
    }
    if (failedPages_.count(page->key)) return nullptr;
    if (uploads_) {
        bvn::LoadProfile timer(true);
        auto view=uploads_->claim(page->key);
        const double waited=timer.lap();
        stats.decode+=waited;
        if (view) {
            countAtlas(*page);
            if (traceTimeline()) std::printf("[atlas-claim] page=%s wait=%.3f\n",page->key.c_str(),waited);
            return remember(page->key,std::move(view),size_t(page->width)*page->height*4,
                            page->archiveBytes && page->archiveBytes<=textureBudget_/2);
        }
    }
    // The compressed page reader joins an in-flight decode, including on a
    // cold volume before the local mirror exists. Falling back prematurely
    // would open an entire ZIP directory and decode a second PNG on the
    // render thread while the worker is already producing these pixels.
    const auto decoded=stats.decode,uploaded=stats.upload;
    auto srv=createPage(device_.Get(),page,stats.decode,stats.upload);
    if (std::getenv("BVN_TEXTURE_TRACE"))
        printf("[texture] blocking=%s decode=%.2f upload=%.2f ms\n",page->key.c_str(),
               stats.decode-decoded,stats.upload-uploaded);
    ++stats.images;
    if (!srv) {
        failedPages_.insert(page->key);
        return nullptr;
    }
    countAtlas(*page);
    return remember(page->key,srv,size_t(page->width)*page->height*4,
                    page->archiveBytes && page->archiveBytes<=textureBudget_/2);
}

// A mask has its own normalized UV space and clamp boundaries. Preserve
// those even when the source shares an atlas with opaque neighbors. One
// GPU copy on first use avoids re-reading the individual PNG from disk.
ID3D11ShaderResourceView* D3DRenderer::loadMask(const std::string& path,
                          const bvn::TextureRegion& region,int w,int h) {
    if (auto it=textures_.find(path); it!=textures_.end()) {
        touchTexture(it->second);
        return it->second.srv.Get();
    }
    auto& page=region.page;
    if (page && w>0 && h>0 && region.x>=0 && region.y>=0 &&
        uint64_t(region.x)+w<=page->width && uint64_t(region.y)+h<=page->height) {
        if (auto* atlas=loadRegion(region)) {
            ComPtr<ID3D11Resource> source;
            atlas->GetResource(&source);
            D3D11_TEXTURE2D_DESC td={};
            td.Width=UINT(w); td.Height=UINT(h);
            td.MipLevels=td.ArraySize=td.SampleDesc.Count=1;
            td.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
            td.Usage=D3D11_USAGE_DEFAULT;
            td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
            ComPtr<ID3D11Texture2D> sub;
            Texture view;
            if (SUCCEEDED(device_->CreateTexture2D(&td,nullptr,&sub)) &&
                SUCCEEDED(device_->CreateShaderResourceView(sub.Get(),nullptr,&view))) {
                D3D11_BOX box{UINT(region.x),UINT(region.y),0,UINT(region.x+w),UINT(region.y+h),1};
                ctx_->CopySubresourceRegion(sub.Get(),0,0,0,0,source.Get(),0,&box);
                return remember(path,std::move(view),size_t(w)*h*4);
            }
        }
    }
    return loadPng(path);
}

void D3DRenderer::touchTexture(ImageEntry& entry) {
    auto& order=textureOrder_[entry.compact];
    if (order.back()!=*entry.position) order.splice(order.end(),order,entry.position);
    entry.lastUse=++textureClock_;
}

ID3D11ShaderResourceView* D3DRenderer::remember(const std::string& path, Texture srv, size_t bytes, bool compact) {
    if (auto found=textures_.find(path); found!=textures_.end()) {
        touchTexture(found->second);
        return found->second.srv.Get();
    }
    auto victim=[&](bool compactTier) {
        for (auto key:textureOrder_[compactTier]) {
            auto it=textures_.find(*key);
            auto view=it->second.srv.Get();
            if (view!=curSrv_ && view!=maskSrv_.Get()) return it;
        }
        return textures_.end();
    };
    // Reserve up to half the budget for small atlases. Above that limit
    // compare just the two oldest eligible entries, never the whole cache.
    while (textures_.size()>=4096 || textureBytes_+bytes>textureBudget_) {
        auto oldest=victim(false);
        if (oldest==textures_.end() || compactBytes_>textureBudget_/2) {
            auto reserved=victim(true);
            if (oldest==textures_.end() ||
                (reserved!=textures_.end() && reserved->second.lastUse<oldest->second.lastUse))
                oldest=reserved;
        }
        if (oldest==textures_.end()) break;
        const auto& entry=oldest->second;
        if (traceTimeline())
            std::printf("[atlas-evict] page=%s compact=%d activeMiB=%zu compactMiB=%zu\n",
                        oldest->first.c_str(),int(entry.compact),textureBytes_>>20,compactBytes_>>20);
        textureOrder_[entry.compact].erase(entry.position);
        textureBytes_-=entry.bytes;
        if (entry.compact) compactBytes_-=entry.bytes;
        textures_.erase(oldest);
    }
    auto inserted=textures_.emplace(path, ImageEntry{std::move(srv),++textureClock_,bytes,compact,{}});
    auto& order=textureOrder_[compact];
    inserted.first->second.position=order.insert(order.end(),&inserted.first->first);
    textureBytes_+=bytes;
    if (compact) compactBytes_+=bytes;
    return inserted.first->second.srv.Get();
}
