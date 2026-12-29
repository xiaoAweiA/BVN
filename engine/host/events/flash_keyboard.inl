// Keyboard uses virtual key codes for keyCode and a different Unicode range
// for printable names. The KEYNAME_ and STRING_ constants share this order.
void installKeyboard(Atom global) {
    auto kb=define(global,"flash.ui","Keyboard","Object");
    auto put=[kb](const std::string& name,Atom value) {
        as3rt_set_prop(kb,name,value);
        as3rt_class_read_only(kb,name);
    };
    for (int i=0;i<26;++i) put(std::string(1,char('A'+i)),as3rt_int('A'+i));
    for (int i=0;i<10;++i) {
        put("NUMBER_"+std::to_string(i),as3rt_int('0'+i));
        put("NUMPAD_"+std::to_string(i),as3rt_int(96+i));
    }
    for (int i=1;i<=15;++i) put("F"+std::to_string(i),as3rt_int(111+i));
    // Preserve the older player aliases ALT and CTRL alongside ALTERNATE and CONTROL.
    static constexpr std::pair<const char*,int> keyCodes[]={
        {"BACKSPACE",8},{"TAB",9},{"ENTER",13},{"COMMAND",15},{"SHIFT",16},{"CONTROL",17},{"CTRL",17},
        {"ALTERNATE",18},{"ALT",18},{"CAPS_LOCK",20},{"NUMPAD",21},{"ESCAPE",27},{"SPACE",32},{"PAGE_UP",33},
        {"PAGE_DOWN",34},{"END",35},{"HOME",36},{"LEFT",37},{"UP",38},{"RIGHT",39},{"DOWN",40},{"INSERT",45},
        {"DELETE",46},{"NUMPAD_MULTIPLY",106},{"NUMPAD_ADD",107},{"NUMPAD_ENTER",108},{"NUMPAD_SUBTRACT",109},
        {"NUMPAD_DECIMAL",110},{"NUMPAD_DIVIDE",111},{"SEMICOLON",186},{"EQUAL",187},{"COMMA",188},
        {"MINUS",189},{"PERIOD",190},{"SLASH",191},{"BACKQUOTE",192},{"LEFTBRACKET",219},{"BACKSLASH",220},
        {"RIGHTBRACKET",221},{"QUOTE",222},{"RED",16777216},{"GREEN",16777217},{"YELLOW",16777218},
        {"BLUE",16777219},{"CHANNEL_UP",16777220},{"CHANNEL_DOWN",16777221},{"RECORD",16777222},
        {"PLAY",16777223},{"PAUSE",16777224},{"STOP",16777225},{"FAST_FORWARD",16777226},{"REWIND",16777227},
        {"SKIP_FORWARD",16777228},{"SKIP_BACKWARD",16777229},{"NEXT",16777230},{"PREVIOUS",16777231},
        {"LIVE",16777232},{"LAST",16777233},{"MENU",16777234},{"INFO",16777235},{"GUIDE",16777236},
        {"EXIT",16777237},{"BACK",16777238},{"AUDIO",16777239},{"SUBTITLE",16777240},{"DVR",16777241},
        {"VOD",16777242},{"INPUT",16777243},{"SETUP",16777244},{"HELP",16777245},{"MASTER_SHELL",16777246},
        {"SEARCH",16777247}
    };
    for (auto [name,code]:keyCodes) put(name,as3rt_int(code));
    static constexpr std::pair<const char*,const char*> special[]={
        {"UPARROW","Up"},{"DOWNARROW","Down"},{"LEFTARROW","Left"},{"RIGHTARROW","Right"},{"F1","F1"},
        {"F2","F2"},{"F3","F3"},{"F4","F4"},{"F5","F5"},{"F6","F6"},{"F7","F7"},{"F8","F8"},{"F9","F9"},
        {"F10","F10"},{"F11","F11"},{"F12","F12"},{"F13","F13"},{"F14","F14"},{"F15","F15"},{"F16","F16"},
        {"F17","F17"},{"F18","F18"},{"F19","F19"},{"F20","F20"},{"F21","F21"},{"F22","F22"},{"F23","F23"},
        {"F24","F24"},{"F25","F25"},{"F26","F26"},{"F27","F27"},{"F28","F28"},{"F29","F29"},{"F30","F30"},
        {"F31","F31"},{"F32","F32"},{"F33","F33"},{"F34","F34"},{"F35","F35"},{"INSERT","Insert"},
        {"DELETE","Delete"},{"HOME","Home"},{"BEGIN","Begin"},{"END","End"},{"PAGEUP","PgUp"},
        {"PAGEDOWN","PgDn"},{"PRINTSCREEN","PrntScrn"},{"SCROLLLOCK","ScrlLck"},{"PAUSE","Pause"},
        {"SYSREQ","SysReq"},{"BREAK","Break"},{"RESET","Reset"},{"STOP","Stop"},{"MENU","Menu"},
        {"USER","User"},{"SYSTEM","Sys"},{"PRINT","Print"},{"CLEARLINE","ClrLn"},{"CLEARDISPLAY","ClrDsp"},
        {"INSERTLINE","InsLn"},{"DELETELINE","DelLn"},{"INSERTCHAR","InsChr"},{"DELETECHAR","DelChr"},
        {"PREV","Prev"},{"NEXT","Next"},{"SELECT","Select"},{"EXECUTE","Exec"},{"UNDO","Undo"},
        {"REDO","Redo"},{"FIND","Find"},{"HELP","Help"},{"MODESWITCH","ModeSw"}
    };
    auto names=as3rt_new_array();
    char16_t code=0xf700;
    for (auto [key,display]:special) {
        auto name=as3rt_make_string(display);
        as3rt_array_push(names,name);
        put(std::string("KEYNAME_")+key,name);
        put(std::string("STRING_")+key,as3rt_make_string_utf16({&code,1}));
        ++code;
    }
    put("CharCodeStrings",names);
    // Read the state from the calling UI thread each time. Neither a value
    // captured during startup nor a key-down test reflects a lock toggle.
    auto read=[kb](const char* name, Handler get) {
        as3rt_class_add_getter(kb,name,as3rt_make_host_function(name,get));
        as3rt_class_read_only(kb,name);
    };
    read("capsLock",[](Atom,int,Atom*) {return as3rt_boolv((GetKeyState(VK_CAPITAL)&1)!=0);});
    read("numLock",[](Atom,int,Atom*) {return as3rt_boolv((GetKeyState(VK_NUMLOCK)&1)!=0);});
    read("hasVirtualKeyboard",[](Atom,int,Atom*) {return as3rt_boolv(false);});
    read("physicalKeyboardType",[](Atom,int,Atom*) {return as3rt_make_string("alphanumeric");});
    as3rt_set_prop(kb,"isAccessible",as3rt_make_host_function("isAccessible",
        [](Atom,int,Atom*) {return as3rt_boolv(true);}));

    constants(define(global,"flash.ui","KeyboardType","Object"),{
        {"ALPHANUMERIC","alphanumeric"},{"KEYPAD","keypad"},{"NONE","none"}});
    constants(define(global,"flash.ui","MouseCursor","Object"),{
        {"ARROW","arrow"},{"AUTO","auto"},{"BUTTON","button"},{"HAND","hand"},{"IBEAM","ibeam"}});
    constants(define(global,"flash.ui","MultitouchInputMode","Object"),{
        {"GESTURE","gesture"},{"NONE","none"},{"TOUCH_POINT","touchPoint"}});
    auto numbers=[](Atom cls,std::initializer_list<std::pair<const char*,int>> entries) {
        for (auto [name,value]:entries) {
            as3rt_set_prop(cls,name,as3rt_int(value));
            as3rt_class_read_only(cls,name);
        }
    };
    numbers(define(global,"flash.ui","KeyLocation","Object"),{
        {"D_PAD",4},{"LEFT",1},{"NUM_PAD",3},{"RIGHT",2},{"STANDARD",0}});
    numbers(define(global,"flash.events","EventPhase","Object"),{
        {"AT_TARGET",2},{"BUBBLING_PHASE",3},{"CAPTURING_PHASE",1}});
}
