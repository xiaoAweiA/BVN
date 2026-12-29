// Event.formatToString uses ordinary property reads, including custom
// getters on AS3 subclasses. It quotes Strings, leaving null unquoted.
static void eventProperty(std::string& s,uint64_t self,const std::string& name) {
    auto value=as3rt_get_prop(self,name);
    if (as3rt_exception_pending()) return;
    if (as3rt_tag_of(value)==5 && as3rt_is_sealed(self) &&
        !as3rt_has_own_prop(self,name)) {
        as3rt_raise_error("ReferenceError","Error #1069: Property "+name+" not found.");
        return;
    }
    s+=" "+name+"=";
    if (as3rt_tag_of(value)==6) s+='"';
    s+=as3rt_to_string(value);
    if (as3rt_tag_of(value)==6) s+='"';
}
static uint64_t eventFormat(uint64_t self,int n,uint64_t* args) {
    if (!n) {
        as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
        return as3rt_undefined();
    }
    std::string text="["+as3rt_to_string(args[0]);
    for (int i=1;i<n && !as3rt_exception_pending();++i)
        eventProperty(text,self,as3rt_to_string(args[i]));
    return as3rt_make_string(text+"]");
}
static uint64_t eventText(uint64_t self,const char* name,
                          std::initializer_list<const char*> more={}) {
    std::string text=std::string("[")+name;
    for (auto key:{"type","bubbles","cancelable","eventPhase"}) eventProperty(text,self,key);
    for (auto key:more) eventProperty(text,self,key);
    return as3rt_make_string(text+"]");
}
static uint64_t keyboardText(uint64_t self,int,uint64_t*) {
    return eventText(self,"KeyboardEvent",{"charCode","keyCode","keyLocation","ctrlKey","altKey",
                                           "shiftKey","controlKey","commandKey"});
}
static uint64_t mouseText(uint64_t self,int,uint64_t*) {
    return eventText(self,"MouseEvent",{"localX","localY","stageX","stageY","relatedObject","ctrlKey","altKey",
                                        "shiftKey","buttonDown","delta","commandKey","controlKey","clickCount"});
}
template<bool horizontal> static uint64_t pointerCoordinate(uint64_t self,int,uint64_t*) {
    const double x=as3rt_get_number_prop(self,"localX");
    const double y=as3rt_get_number_prop(self,"localY");
    if (std::isnan(horizontal ? x : y)) return as3rt_double(NAN);
    auto* dl=DisplayList::g_active;
    auto* node=dl ? dl->node(as3rt_get_own_prop(self,"target")) : nullptr;
    if (!node) return as3rt_double(0);
    auto p=twips::world(*dl,node).apply({twips::coordinate(x),twips::coordinate(y)});
    return as3rt_double(double(horizontal ? p.x : p.y)/20);
}
static uint64_t invalidateStage(uint64_t,int count,uint64_t*) {
    if (count) as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
    else if (auto* dl=DisplayList::g_active) dl->invalidateStage();
    return as3rt_undefined();
}
static uint64_t updateAfterEvent(uint64_t,int count,uint64_t*) {
    if (count) as3rt_raise_error("ArgumentError","Error #1063: Argument count mismatch.");
    else if (auto* dl=DisplayList::g_active) dl->requestRedraw();
    return as3rt_undefined();
}
static void installEventFields(uint64_t event,uint64_t key,uint64_t mouse,uint64_t touch) {
    for (auto cls:{event,key,mouse,touch}) as3rt_set_class_attributes(cls,1,0x16);
    for (auto name:{"type","bubbles","cancelable","target","currentTarget","eventPhase"})
        as3rt_class_field(event,name,As3Field::ReadOnly);
    as3rt_class_add_method(event,"formatToString",as3rt_make_host_function("formatToString",eventFormat));
    as3rt_class_add_method(key,"toString",as3rt_make_host_function("KeyboardEvent.toString",keyboardText));
    as3rt_class_add_method(mouse,"toString",as3rt_make_host_function("MouseEvent.toString",mouseText));
    for (auto cls:{key,mouse,touch}) {
        as3rt_class_add_method(cls,"updateAfterEvent",as3rt_make_host_function("updateAfterEvent",updateAfterEvent));
        for (auto name:{"ctrlKey","altKey","shiftKey","controlKey","commandKey"})
            as3rt_class_field(cls,name,As3Field::Boolean);
    }
    for (auto name:{"charCode","keyCode","keyLocation"}) as3rt_class_field(key,name,As3Field::UInt);
    for (auto cls:{mouse,touch}) {
        for (auto name:{"localX","localY"}) as3rt_class_field(cls,name,As3Field::Number);
        as3rt_class_field(cls,"isRelatedObjectInaccessible",As3Field::Boolean);
        as3rt_class_field(cls,"stageX",As3Field::ReadOnly);
        as3rt_class_field(cls,"stageY",As3Field::ReadOnly);
        as3rt_class_add_getter(cls,"stageX",as3rt_make_host_function("get stageX",pointerCoordinate<true>));
        as3rt_class_add_getter(cls,"stageY",as3rt_make_host_function("get stageY",pointerCoordinate<false>));
    }
    as3rt_class_field(mouse,"buttonDown",As3Field::Boolean);
    as3rt_class_field(mouse,"delta",As3Field::Int);
    as3rt_class_field(mouse,"clickCount",As3Field::Int);
    as3rt_class_field(touch,"touchPointID",As3Field::Int);
    as3rt_class_field(touch,"isPrimaryTouchPoint",As3Field::Boolean);
    for (auto name:{"sizeX","sizeY","pressure"}) as3rt_class_field(touch,name,As3Field::Number);
}
