#pragma once
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstdint>

namespace bvn {
// Synchronous bands on the Windows worker pool. Only immutable inputs and
// disjoint pixel rows may be touched here. The display thread resolves
// deferred sources, allocates buffers, runs AS3 and publishes results.
inline unsigned pixelWorkers(int height,uint64_t cost) {
    if (height<4 || cost<65536) return 1;
    static const unsigned capacity=[] {
        if (std::getenv("BVN_PIXEL_SERIAL")) return 1u;
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        return std::clamp(unsigned(info.dwNumberOfProcessors),1u,8u);
    }();
    return std::min({capacity,unsigned(height),unsigned(1+cost/65536)});
}
template<class Callback>
void pixelRows(int height,unsigned workers,const Callback& process) {
    if (workers<=1) { process(0,0,height); return; }
    struct Job {
        const Callback& callback;
        int height,step;
        std::atomic<unsigned> lane{0};
        std::atomic<int> row{0};
        void run() {
            const unsigned id=lane.fetch_add(1,std::memory_order_relaxed);
            for (;;) {
                int start=row.fetch_add(step,std::memory_order_relaxed);
                if (start>=height) break;
                callback(id,start,std::min(start+step,height));
            }
        }
        static void CALLBACK work(PTP_CALLBACK_INSTANCE,void* arg,PTP_WORK) {
            static_cast<Job*>(arg)->run();
        }
    };
    Job job{process,height,std::max(1,height/int(workers*6))};
    auto task=CreateThreadpoolWork(Job::work,&job,nullptr);
    if (!task) { process(0,0,height); return; }
    for (unsigned i=1;i<workers;++i) SubmitThreadpoolWork(task);
    job.run();
    // All bands have now been claimed. Cancel callbacks that have not started.
    WaitForThreadpoolWorkCallbacks(task,TRUE);
    CloseThreadpoolWork(task);
}
}
