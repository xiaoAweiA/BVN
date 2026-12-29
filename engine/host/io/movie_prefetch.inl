// Included by flash_api_loader.cpp. The selected movies are a small subset
// of the library. Read only mounted paths. Never expose a script object to a
// worker, and never publish a class before its original AS3 load callback.
static bool movieStamp(const std::string& path,uint64_t& size,uint64_t& stamp) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(std::filesystem::u8path(path).c_str(),GetFileExInfoStandard,&data) ||
        (data.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)) return false;
    size=(uint64_t(data.nFileSizeHigh)<<32)|data.nFileSizeLow;
    stamp=(uint64_t(data.ftLastWriteTime.dwHighDateTime)<<32)|data.ftLastWriteTime.dwLowDateTime;
    return size>=8 && size<=256ull*1024*1024;
}

bool FlashApi::MovieCache::Request::current() const {
    uint64_t observedSize=0,observedStamp=0;
    return movieStamp(path,observedSize,observedStamp) && size==observedSize && stamp==observedStamp;
}

bool FlashApi::LibraryWarmup::pending() const {
    for (const auto& job:jobs)
        if (job.valid() && job.wait_for(std::chrono::seconds(0))==std::future_status::timeout)
            return true;
    return false;
}

bool FlashApi::LibraryWarmup::defer(uint64_t owner,const char* name) {
    if (receiver==owner && method==name) return true;
    if (!pending()) return false;
    receiver=owner;
    method=name;
    return true;
}

void FlashApi::LibraryWarmup::poll(DisplayList& display) {
    if (!receiver || pending()) return;
    // Clear before re-entering the VM. This callback may immediately start
    // a different selection or synchronously dispatch another completion.
    auto owner=receiver;
    auto name=std::move(method);
    receiver=0;
    jobs.clear();
    as3rt_call_method(owner,name,{});
    if (as3rt_exception_pending()) display.reportException("library completion",as3rt_exception_take());
}

void FlashApi::warmMovies(const std::vector<std::string>& files,const std::vector<std::string>& libraries) {
    libraryWarmup={};
    if (!backgroundLoads || !modProfile() || std::getenv("BVN_NO_MOVIE_WARMUP")) return;
    if (!movieSources_) movieSources_=std::make_shared<MovieCache>();
    reapPreparations();
    movieSources_->ahead.clear();
    auto schedule=[&](const std::vector<std::string>& urls,bool direct) {
        using Request=MovieCache::Request;
        std::vector<std::shared_ptr<Request>> jobs;
        for (const auto& url:urls) {
            auto path=modProfile().asset(url);
            if (path.empty() || jobs.size()>=12 || movieSources_->ahead.count(path)) continue;
            auto request=std::make_shared<Request>();
            request->path=path;
            movieSources_->ahead.emplace(path,request);
            jobs.push_back(std::move(request));
        }
        if (jobs.empty()) return;
        try {
            auto task=std::async(std::launch::async,[cache=movieSources_,jobs,direct]() {
                uint64_t budget=256ull*1024*1024;
                for (const auto& job:jobs) {
                    std::shared_ptr<MovieSource> result;
                    try {
                        auto read=[job,cache,direct,&budget]() -> std::shared_ptr<MovieSource> {
                            if (!movieStamp(job->path,job->size,job->stamp) || job->size>budget) return {};
                            std::ifstream f(std::filesystem::u8path(job->path),std::ios::binary);
                            if (!f) return {};
                            auto input=std::make_shared<MovieCache::Buffer>(size_t(job->size));
                            if (!f.read(reinterpret_cast<char*>(input->data()),std::streamsize(input->size())) ||
                                !job->current()) return {};
                            const auto* p=input->data();
                            if ((p[0]!='F' && p[0]!='C' && p[0]!='Z') || p[1]!='W' || p[2]!='S') return {};
                            budget-=job->size;
                            if (!direct) job->input=input;
                            job->ready.store(true);
                            return cache->decode(*input,true);
                        };
                        result=read();
                    } catch (const std::exception&) {
                        // A speculative read never replaces the ordinary load
                        // or reports a premature IOError event to the movie.
                    }
                    job->finished.set_value(std::move(result));
                }
                return std::shared_ptr<MovieSource>{};
            }).share();
            preparing_.push_back(std::move(task));
            if (direct) for (const auto& request:jobs) libraryWarmup.jobs.push_back(request->task);
        } catch (const std::system_error&) {
            for (auto& job:jobs) movieSources_->ahead.erase(job->path);
        }
    };
    // Keep effect-library I/O independent of a large compressed fighter SWF.
    schedule(files,false);
    schedule(libraries,true);
}

std::shared_ptr<std::vector<uint8_t>> FlashApi::warmFile(const std::string& path) {
    if (!movieSources_ || path.empty()) return {};
    auto it=movieSources_->ahead.find(path);
    if (it==movieSources_->ahead.end()) return {};
    auto& job=*it->second;
    if (!job.ready.load() || !job.input || !job.current()) return {};
    if (LoadProfile::enabled()) printf("[warm-file] size=%zu\n",job.input->size());
    return job.input;
}

bool FlashApi::linkWarmMovie(const std::string& url,int domain,uint64_t& content,std::string& error) {
    if (!movieSources_) return false;
    auto it=movieSources_->ahead.find(modProfile().asset(url));
    if (it==movieSources_->ahead.end()) return false;
    auto job=it->second;
    if (!job->ready.load() || !job->current()) return false;
    LoadProfile t;
    if (!job->task.get()) return false;
    if (LoadProfile::enabled()) printf("[warm-effect] wait=%.2f size=%llu\n",t.lap(),job->size);
    content=linkMovie(job->task,domain,url,&error,{});
    return true;
}
