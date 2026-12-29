    // Members of Runtime. No Array payload is copied for these bounds.
    // An AS3 Array's logical length can exceed its materialized range.
    // Deleting a value inside a dense range leaves a hole there. Creating
    // a length-only Array never materializes that range. The distinction is
    // observable when splice, pop and length access sparse positions.
    struct ArrayWindow {
        size_t first=0, end=0, count=0, capacity=0;
        bool sparse=false;
        static bool useSparse(size_t width,size_t live) {
            return width>32 && width>4*(live+1);
        }
        // A lower write may consume spare cells to its left. These are
        // observable slots, independent of the native vector's capacity.
        // The bundled 32-bit AIR probe measures growth in Atom units.
        void reserve(size_t needed) {
            if (needed<=capacity) return;
            constexpr size_t page=1024, usable=page-40;
            auto want=std::max<size_t>(4,(needed+(needed>>2)+1)&~size_t(1));
            if (want<32) capacity=want;
            else if (want<40) capacity=((want+2+3)&~size_t(3))-2;
            else if (want+2<=usable/2) {
                size_t perPage=usable/(want+2);
                capacity=((usable/perPage)&~size_t(1))-2;
            } else capacity=((want+10+page-1)&~(page-1))-10;
        }
        void include(size_t i) {
            const bool growing=first==end || i<first || i>=end;
            if (first==end) first=i;
            end=std::max(end,i+1);
            if (growing) sparse |= useSparse(end-std::min(i,first),count+1);
            reserve(end-std::min(i,first));
            if (i<first) first=end-std::min(capacity,end);
            ++count;
        }
    };
    std::unordered_map<size_t,ArrayWindow> arrayWindows;
    ArrayWindow arrayWindow(size_t h,size_t length) const {
        if (vectorData[h].hasWindow) return arrayWindows.at(h);
        return {0,length,length,std::max<size_t>(length,vectorData[h].retained)};
    }
    void setArrayWindow(size_t h, ArrayWindow w) {
        const auto n=arrays[h].size();
        w.capacity=std::max<size_t>(w.capacity,vectorData[h].retained);
        w.reserve(w.end-w.first);
        vectorData[h].retained=uint32_t(w.capacity);
        if (w.sparse) { w.first=0; w.end=n; }
        if (n && (w.sparse || w.first || w.end!=n || w.count!=n)) {
            arrayWindows[h]=w;
            vectorData[h].hasWindow=true;
        } else if (vectorData[h].hasWindow) {
            arrayWindows.erase(h);
            vectorData[h].hasWindow=false;
        }
    }
    static size_t present(const std::vector<uint64_t>& v,size_t from,size_t to) {
        return size_t(std::count_if(v.begin()+from,v.begin()+to,[](uint64_t a){ return a!=arrayHole(); }));
    }
    void setArrayLength(size_t h,size_t n) {
        auto& items=arrays[h];
        const size_t old=items.size();
        if (n==old) return;
        if (!old) {
            if (resizeArray(h,n)) setArrayWindow(h,{});
            return;
        }
        auto w=arrayWindow(h,old);
        if (n<old) {
            vectorData[h].retained=uint32_t(w.capacity);
            if (n<=w.first) w={};
            else if (n>w.end) {
                // AIR 3.4 exposed null values while trimming a length-only
                // tail. Newer runtimes keep holes and prototype lookups.
                if (legacyAir) {
                    std::fill(items.begin()+w.end,items.begin()+n,pack(4,0));
                    w.count+=n-w.end;
                    w.end=n;
                }
            } else {
                w.count=w.count==old ? n : w.count-present(items,n,w.end);
                w.end=n;
            }
        } else { w.end=n; w.sparse |= ArrayWindow::useSparse(n-w.first,w.count); }
        if (resizeArray(h,n)) setArrayWindow(h,w);
    }
    void arrayPut(size_t h,size_t i,uint64_t value) {
        auto& items=arrays[h];
        const auto n=items.size();
        if (i<n && items[i]!=arrayHole()) { items[i]=value; return; }
        if (i>=n && !resizeArray(h,i+1)) return;
        items[i]=value;
        if (i>n || vectorData[h].hasWindow) {
            auto w=arrayWindow(h,n);
            if (i<n && w.count==n) return; // literal allocated for direct filling
            w.include(i);
            setArrayWindow(h,w);
        }
    }
    void retainArrayCells(size_t h) {
        auto& record=vectorData[h];
        if (!record.type && arrays[h].size()>record.retained) record.retained=uint32_t(arrays[h].size());
    }
    void deleteArrayIndex(size_t h,size_t i) {
        auto& items=arrays[h];
        if (i>=items.size() || items[i]==arrayHole()) return;
        auto w=arrayWindow(h,items.size());
        items[i]=arrayHole();
        if (w.count && !--w.count && !w.sparse) w={};
        w.sparse |= ArrayWindow::useSparse(w.end-w.first,w.count);
        setArrayWindow(h,w);
    }
    void prepareUnshift(size_t h,size_t count) {
        auto& w=arrayWindows.at(h);
        w.sparse |= ArrayWindow::useSparse(w.end+count,w.count+count);
        if (!w.sparse) return;
        auto& items=arrays[h];
        for (size_t i=0;i<items.size();++i)
            if (items[i]==arrayHole()) items[i]=indexedValue(h,i);
        w.count=items.size();
    }
    void arrayAdded(size_t h,size_t count,bool front) {
        if (!count) return;
        auto w=arrayWindows.at(h);
        if (front) { w.first=0; w.end+=count; }
        else w.end=arrays[h].size();
        w.count+=count;
        w.sparse |= ArrayWindow::useSparse(w.end-w.first,w.count);
        setArrayWindow(h,w);
    }
    uint64_t arrayTake(size_t h,bool front) {
        auto& items=arrays[h];
        auto w=arrayWindow(h,items.size());
        size_t pos=front ? 0 : w.end ? w.end-1 : items.size()-1;
        uint64_t v=w.sparse ? indexedValue(h,pos) : items[pos];
        if (w.sparse && front) {
            for (size_t i=1;i<items.size();++i) if (items[i]==arrayHole()) items[i]=indexedValue(h,i);
            w.count=items.size();
        }
        if ((items[pos]!=arrayHole() || (w.sparse && front)) && w.count) --w.count;
        if (front) {
            items.erase(items.begin());
            if (w.first) --w.first;
        } else {
            items[pos]=arrayHole();
            items.pop_back();
        }
        if (w.end) --w.end;
        if (w.first==w.end) w={};
        setArrayWindow(h,w);
        return arrayValue(v);
    }
    void reverseElements(size_t h) {
        auto& items=arrays[h];
        auto w=arrayWindow(h,items.size());
        if (w.sparse) {
            for (size_t i=0;i<items.size();++i) {
                if (i+i+1==items.size() || items[i]!=arrayHole()) continue;
                items[i]=indexedValue(h,i);
                ++w.count;
            }
            setArrayWindow(h,w);
        }
        std::reverse(items.begin()+w.first,items.begin()+w.end);
        if (w.first) {
            std::move(items.begin()+w.first,items.begin()+w.end,items.begin());
            w.end-=w.first;
            w.first=0;
            std::fill(items.begin()+w.end,items.end(),arrayHole());
            setArrayWindow(h,w);
        }
    }
    void spliceWindow(size_t h,size_t start,size_t remove,uint64_t* added,size_t count,size_t out) {
        auto& items=arrays[h];
        auto& removed=arrays[out];
        auto w=arrayWindow(h,items.size());
        if (start==items.size() && !remove && !count) return;
        const size_t after=start+remove;
        // Dense splice moves even deleted slots verbatim. A splice outside
        // the backing store performs indexed reads for each moved element.
        if (!w.sparse && start>=w.first && after<=w.end) {
            removed.assign(items.begin()+start,items.begin()+after);
            const auto used=present(removed,0,remove);
            setArrayWindow(out,{0,remove,used});
            w.count=w.count-used+count;
            w.end=w.end-remove+count;
            if (w.first==w.end) w={};
        } else {
            removed.reserve(remove);
            for (size_t i=start;i<after;++i) removed.push_back(indexedValue(h,i));
            for (size_t i=after;i<items.size();++i)
                if (items[i]==arrayHole()) items[i]=indexedValue(h,i);
            const size_t prefix=present(items,0,start);
            const size_t tail=items.size()-after+count;
            if (tail) {
                const size_t length=start+tail;
                if (!w.sparse) {
                    if (count>remove) {
                        for (size_t i=length;i>start+count;--i) w.include(i-1);
                    } else {
                        for (size_t i=start+count;i<length;++i) w.include(i);
                    }
                    for (size_t i=start;i<start+count;++i) w.include(i);
                }
                w.end=length;
                w.count=prefix+tail;
            }
            else {
                w.count=prefix;
                if (!w.count && !w.sparse) w={};
                if (w.end<start) {
                    std::fill(items.begin()+w.end,items.begin()+start,pack(4,0));
                    w.count+=start-w.end;
                }
                w.end=start;
            }
        }
        items.erase(items.begin()+start,items.begin()+after);
        if (count) items.insert(items.begin()+start,added,added+count);
        setArrayWindow(h,w);
    }
    void recheckWindow(size_t h) {
        if (!vectorData[h].hasWindow) return;
        auto& items=arrays[h];
        const size_t n=items.size();
        auto count=present(items,0,n);
        setArrayWindow(h,{0,n,count});
    }
    void concatWindow(size_t h,size_t out,int argc,uint64_t* args) {
        if (arrayWindows.empty()) return;
        auto n=arrays[h].size();
        auto w=arrayWindow(h,n);
        for (int i=0; i<argc; ++i) {
            size_t other=tag_of(args[i])==9 ? payload(args[i]) : 0;
            size_t len=tag_of(args[i])==9 ? arrays[other].size() : 1;
            auto extra=tag_of(args[i])==9 ? arrayWindow(other,len) : ArrayWindow{0,1,1};
            if (extra.end>extra.first) {
                if (w.first==w.end) w.first=n+extra.first;
                w.end=n+extra.end;
                w.count+=extra.count;
            }
            n+=len;
        }
        w.first=0;
        if (w.sparse || ArrayWindow::useSparse(n,w.count)) {
            auto& items=arrays[out];
            for (size_t i=0;i<n;++i) if (items[i]==arrayHole()) items[i]=indexedValue(out,i);
            if (!w.sparse) setArrayWindow(out,{0,n,n,0,true});
            return;
        }
        setArrayWindow(out,w);
    }
