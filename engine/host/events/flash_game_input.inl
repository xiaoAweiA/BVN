// Included by flash_platform.cpp, in the bvn namespace.
namespace {
using Pad=GameInputHub::Pad;
using Snapshot=GameInputHub::Snapshot;
constexpr size_t maxGameSamples=32000;

GameInputHub::Sample gamepadSample(unsigned slot) {
    XINPUT_STATE state{};
    GameInputHub::Sample sample;
    if (XInputGetState(slot,&state)!=ERROR_SUCCESS) return sample;
    sample.connected=true;
    const auto& p=state.Gamepad;
    auto axis=[](SHORT n) { return n/(n<0?32768.f:32767.f); };
    sample.values={axis(p.sThumbLX),axis(p.sThumbLY),axis(p.sThumbRX),axis(p.sThumbRY)};
    const WORD buttons[]={XINPUT_GAMEPAD_A,XINPUT_GAMEPAD_B,XINPUT_GAMEPAD_X,XINPUT_GAMEPAD_Y,
        XINPUT_GAMEPAD_LEFT_SHOULDER,XINPUT_GAMEPAD_RIGHT_SHOULDER,0,0,
        XINPUT_GAMEPAD_BACK,XINPUT_GAMEPAD_START,XINPUT_GAMEPAD_LEFT_THUMB,XINPUT_GAMEPAD_RIGHT_THUMB,
        XINPUT_GAMEPAD_DPAD_UP,XINPUT_GAMEPAD_DPAD_DOWN,XINPUT_GAMEPAD_DPAD_LEFT,XINPUT_GAMEPAD_DPAD_RIGHT};
    for (size_t i=0;i<std::size(buttons);++i)
        sample.values[4+i]=(p.wButtons&buttons[i])?1.f:0.f;
    sample.values[10]=p.bLeftTrigger/255.f;
    sample.values[11]=p.bRightTrigger/255.f;
    return sample;
}
Snapshot discoverPads(unsigned slots) {
    Snapshot result{};
    for (unsigned i=0;i<result.size();++i) if (slots&(1u<<i)) result[i]=gamepadSample(i);
    return result;
}
GameInputHub& inputs(bool enumerate=false) {
    auto& ptr=FlashApi::active->gameInputs;
    if (!ptr) ptr=std::make_unique<GameInputHub>();
    if (enumerate && !ptr->initialized)
        ptr->consume(discoverPads(15),FlashApi::active->elapsedMs,false);
    return *ptr;
}
Pad* lookupPad(Atom self) {
    for (auto& pad:inputs().pads) if (pad.device==self) return &pad;
    return nullptr;
}
int inputIndex(Atom v) {
    double x=as3rt_to_number(v);
    return std::isfinite(x)?int32_t(uint32_t(int64_t(std::fmod(x,4294967296.)))):0;
}
Atom inputError() {
    return missing("IOError","Cannot read from a disabled game input device.");
}
Atom outOfBounds() {
    return missing("RangeError","Error #1506: The specified range is invalid.");
}
Atom passiveInput(Atom,int,Atom*) {
    return missing("ArgumentError","Error #2012: Class cannot be instantiated.");
}
Atom gameInputCtor(Atom self,int,Atom*) {
    inputs().receivers.push_back({self});
    return as3rt_undefined();
}
Atom getDevice(Atom,int n,Atom* args) {
    if (n!=1) return missing("ArgumentError","Error #1063: getDeviceAt requires one index.");
    auto index=inputIndex(args[0]);
    if (index>=0) for (auto& pad:inputs(true).pads)
        if (pad.device && index--==0) return pad.device;
    return outOfBounds();
}
Atom deviceCount(Atom,int,Atom*) {
    int count=0;
    for (auto& pad:inputs(true).pads) if (pad.device) ++count;
    return as3rt_int(count);
}
Atom getControl(Atom self,int n,Atom* args) {
    if (n!=1) return missing("ArgumentError","Error #1063: getControlAt requires one index.");
    auto i=inputIndex(args[0]);
    if (i<0 || i>=20) return outOfBounds();
    // Removed devices retain their identity and metadata as long as AS3
    // owns a reference, even if a different device takes over the slot.
    if (auto pad=lookupPad(self)) return pad->controls[i];
    return as3rt_get_prop(as3rt_get_own_prop(self,"__gameControls"),std::to_string(i));
}
bool inputEnabled(Atom self) { return as3rt_to_bool(as3rt_get_own_prop(self,"enabled"))!=0; }
Atom setInputEnabled(Atom self,int n,Atom* args) {
    if (auto pad=lookupPad(self)) {
        bool value=n && as3rt_to_bool(args[0]);
        as3rt_init_field(self,"enabled",as3rt_boolv(value));
        if (!value) { pad->samples.clear(); pad->caching=false; }
        pad->nextSample=0;
    }
    return as3rt_undefined();
}
Atom setSampleInterval(Atom self,int n,Atom* args) {
    if (!inputEnabled(self)) return inputError();
    auto value=n?inputIndex(args[0]):0;
    if (value<0) return outOfBounds();
    as3rt_init_field(self,"sampleInterval",as3rt_int(value));
    if (auto pad=lookupPad(self)) pad->nextSample=0;
    return as3rt_undefined();
}
Atom getInputValue(Atom self,int,Atom*) {
    if (!inputEnabled(as3rt_get_own_prop(self,"device"))) return inputError();
    return as3rt_get_own_prop(self,"value");
}
Atom startSamples(Atom self,int n,Atom* args) {
    if (n!=2) return missing("ArgumentError","Error #1063: startCachingSamples requires two arguments.");
    auto pad=lookupPad(self);
    if (!pad || !inputEnabled(self)) return inputError();
    auto count=inputIndex(args[0]);
    if (count<=0) return outOfBounds();
    auto width=as3rt_tag_of(args[1])==9 ? inputIndex(as3rt_get_prop(args[1],"length")) : 0;
    if (width<=0) return missing("ArgumentError","Expected one or more control IDs.");
    if (uint64_t(count)*width>maxGameSamples) return missing("MemoryError","Game input buffer limit exceeded.");
    std::vector<unsigned> channels;
    for (int i=0;i<width;++i) {
        auto id=as3rt_to_string(as3rt_get_prop(args[1],std::to_string(i)));
        auto it=std::find_if(pad->controls.begin(),pad->controls.end(),[&](Atom c){
            return as3rt_to_string(as3rt_get_own_prop(c,"id"))==id;
        });
        if (it==pad->controls.end()) return missing("ArgumentError","Unknown control ID.");
        channels.push_back(unsigned(it-pad->controls.begin()));
    }
    pad->channels=std::move(channels);
    pad->samples.clear();
    pad->capacity=size_t(count)*width;
    pad->caching=true;
    return as3rt_undefined();
}
Atom stopSamples(Atom self,int,Atom*) {
    auto pad=lookupPad(self);
    if (!pad || !inputEnabled(self)) return inputError();
    pad->caching=false;
    return as3rt_undefined();
}
Atom readSamples(Atom self,int n,Atom* args) {
    auto pad=lookupPad(self);
    if (!pad || !inputEnabled(self)) return inputError();
    if (!n || as3rt_object_class_name(args[0])!="ByteArray") return missing("ArgumentError","Expected ByteArray.");
    if (n<=1 || !as3rt_to_bool(args[1])) as3rt_call_method(args[0],"clear",{});
    as3rt_set_prop(args[0],"position",as3rt_get_prop(args[0],"length"));
    for (auto sample:pad->samples) {
        as3rt_call_method(args[0],"writeDouble",{as3rt_double(sample)});
        if (as3rt_exception_pending()) return as3rt_undefined();
    }
    int count=pad->channels.empty()?0:int(pad->samples.size()/pad->channels.size());
    pad->samples.clear();
    return as3rt_int(count);
}
Atom inputEventCtor(Atom self,int n,Atom* args) {
    initEvent(self,n,args,false);
    as3rt_init_field(self,"device",arg(n,args,3,as3rt_null()));
    return as3rt_undefined();
}
void installGameInput(Atom global) {
    auto input=define(global,"flash.ui","GameInput","EventDispatcher",gameInputCtor);
    as3rt_set_prop(input,"isSupported",as3rt_boolv(true));
    as3rt_class_read_only(input,"isSupported");
    as3rt_class_add_getter(input,"numDevices",as3rt_make_host_function("get numDevices",deviceCount));
    as3rt_set_prop(input,"getDeviceAt",as3rt_make_host_function("getDeviceAt",getDevice));
    auto event=define(global,"flash.events","GameInputEvent","Event",inputEventCtor);
    as3rt_class_field(event,"device",As3Field::ReadOnly);
    constants(event,{{"DEVICE_ADDED","deviceAdded"},{"DEVICE_REMOVED","deviceRemoved"},
                     {"DEVICE_UNUSABLE","deviceUnusable"}});
    auto device=define(global,"flash.ui","GameInputDevice","EventDispatcher",passiveInput);
    as3rt_set_prop(device,"MAX_BUFFER_SIZE",as3rt_int(int(maxGameSamples)));
    as3rt_class_read_only(device,"MAX_BUFFER_SIZE");
    for (auto key:{"id","name","numControls","enabled","sampleInterval"})
        as3rt_class_field(device,key,As3Field::ReadOnly);
    as3rt_class_add_setter(device,"enabled",as3rt_make_host_function("set enabled",setInputEnabled));
    as3rt_class_add_setter(device,"sampleInterval",as3rt_make_host_function("set sampleInterval",setSampleInterval));
    method(device,"getControlAt",getControl);
    method(device,"startCachingSamples",startSamples);
    method(device,"stopCachingSamples",stopSamples);
    method(device,"getCachedSamples",readSamples);
    auto control=define(global,"flash.ui","GameInputControl","EventDispatcher",passiveInput);
    for (auto key:{"device","id","minValue","maxValue","value"})
        as3rt_class_field(control,key,As3Field::ReadOnly);
    as3rt_class_add_getter(control,"value",as3rt_make_host_function("get value",getInputValue));
}
Atom makeInput(const char* name) {
    auto obj=as3rt_new_object(name);
    as3rt_copy_class_methods(obj,as3rt_domain_get_definition(0,name));
    return obj;
}
void attachPad(Pad& pad,unsigned index) {
    auto device=pad.device=makeInput("GameInputDevice");
    as3rt_init_field(device,"id",as3rt_make_string("XInput_"+std::to_string(index)));
    as3rt_init_field(device,"name",as3rt_make_string("XInput Controller"));
    as3rt_init_field(device,"enabled",as3rt_boolv(false));
    as3rt_init_field(device,"numControls",as3rt_int(int(pad.controls.size())));
    as3rt_init_field(device,"sampleInterval",as3rt_int(0));
    auto list=as3rt_new_array();
    as3rt_init_field(device,"__gameControls",list);
    for (unsigned i=0;i<pad.controls.size();++i) {
        auto c=pad.controls[i]=makeInput("GameInputControl");
        as3rt_array_push(list,c);
        auto name=i<4?"AXIS_"+std::to_string(i):"BUTTON_"+std::to_string(i-4);
        as3rt_init_field(c,"id",as3rt_make_string(name));
        as3rt_init_field(c,"minValue",as3rt_double(i<4?-1.:0.));
        as3rt_init_field(c,"maxValue",as3rt_double(1.));
        as3rt_init_field(c,"value",as3rt_double(0.));
        as3rt_init_field(c,"device",device);
    }
}
void deviceEvent(Atom target,const char* name,Atom device) {
    auto cls=as3rt_domain_get_definition(0,"GameInputEvent");
    auto event=as3rt_instance_new(cls,{as3rt_make_string(name),as3rt_boolv(false),as3rt_boolv(false),device});
    if (!as3rt_exception_pending()) as3rt_call_method(target,"dispatchEvent",{event});
}
} // namespace

void GameInputHub::consume(const Snapshot& state,double now,bool dispatch) {
    initialized=true;
    for (unsigned i=0;i<pads.size();++i) {
        auto& pad=pads[i];
        if (!state[i].connected && pad.device) {
            as3rt_init_field(pad.device,"enabled",as3rt_boolv(false));
            pad=Pad{};
        } else if (state[i].connected && !pad.device) attachPad(pad,i);
    }
    if (!dispatch) return;
    // An event can allocate another GameInput and reallocate receivers.
    // Publish the complete enumeration before running the first callback.
    const size_t count=receivers.size();
    for (size_t k=0;k<count;++k) for (unsigned i=0;i<pads.size();++i) {
        auto old=receivers[k].observed[i],current=pads[i].device;
        if (old==current) continue;
        receivers[k].observed[i]=current;
        auto target=receivers[k].object;
        if (old) deviceEvent(target,"deviceRemoved",old);
        if (current && !as3rt_exception_pending()) deviceEvent(target,"deviceAdded",current);
        if (as3rt_exception_pending()) return;
    }
    for (unsigned i=0;i<pads.size();++i) {
        auto& pad=pads[i];
        if (!pad.device || !inputEnabled(pad.device) || now<pad.nextSample) continue;
        pad.nextSample=now+inputIndex(as3rt_get_own_prop(pad.device,"sampleInterval"));
        const auto& values=state[i].values;
        if (pad.caching) {
            for (auto channel:pad.channels)
                pad.samples.push_back(pad.values[channel]==values[channel]?float(NAN):values[channel]);
            while (pad.samples.size()>pad.capacity) pad.samples.pop_front();
        }
        auto prior=pad.values;
        pad.values=values;
        for (unsigned j=0;j<values.size();++j) if (values[j]!=prior[j])
            as3rt_init_field(pad.controls[j],"value",as3rt_double(values[j]));
        for (unsigned j=0;j<values.size() && inputEnabled(pad.device);++j) if (prior[j]!=values[j]) {
            FlashApi::active->dispatch(pad.controls[j],"change");
            if (as3rt_exception_pending()) return;
        }
    }
}

void GameInputHub::poll(double now) {
    // Connected slots supply this frame's input. Scan unused slots at most
    // once a second, never waiting on a slow USB probe on the frame path.
    auto ready=discovery.valid() && discovery.wait_for(std::chrono::seconds(0))==std::future_status::ready;
    auto state=ready?discovery.get():Snapshot{};
    unsigned empty=0;
    for (unsigned i=0;i<pads.size();++i) {
        if (pads[i].device) state[i]=gamepadSample(i);
        if (!state[i].connected) empty|=1u<<i;
    }
    if (empty && now>=nextScan && !discovery.valid()) {
        nextScan=now+1000;
        discovery=std::async(std::launch::async,discoverPads,empty);
    }
    if (initialized || ready) consume(state,now);
}
