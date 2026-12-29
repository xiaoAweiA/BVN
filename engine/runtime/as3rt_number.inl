// Included inside Runtime. Number, int and uint share these AVM2 methods.
    static std::string largeNumberText(double value) {
        const auto magnitude=std::abs(value);
        if (magnitude>std::numeric_limits<double>::max()/4) {
            int exponent=0;
            // AIR scales exact powers of two by four when building the
            // asymmetric rounding interval. If that scaling overflows,
            // it emits a unit significand at the largest decimal exponent.
            if (std::frexp(magnitude,&exponent)==0.5)
                return std::string(value<0 ? "-1e+" : "1e+")+
                       std::to_string(std::numeric_limits<double>::max_exponent10);
        }
        // A fixed-format conversion prints the full exact integer. AIR
        // first obtains the shortest significant digits, then pads zeros.
        char raw[40];
        auto end=std::to_chars(raw,raw+sizeof raw,value,std::chars_format::scientific).ptr;
        auto marker=std::find(raw,end,'e');
        const int sign=value<0;
        if (magnitude>=1e21) {
            // Large positive exponents keep at most 15 significant
            // digits, with no additional rounding at the cutoff.
            auto limit=raw+sign+16;
            if (marker>limit) return std::string(raw,limit)+std::string(marker,end);
            return std::string(raw,end);
        }
        int exponent=0;
        std::from_chars(marker+2,end,exponent); // exponent is +15 through +20
        std::string text(raw,marker);
        if (text.size()>size_t(sign+1)) text.erase(sign+1,1);
        text.resize(sign+1+exponent,'0');
        return text;
    }
    static std::string subnormalText(double value) {
        // AIR retains the relative precision of a normalized significand
        // for denormals. Standard shortest-roundtrip formatting instead
        // uses the coarser absolute spacing at the bottom of binary64.
        const double magnitude=std::abs(value);
        char raw[48];
        auto end=std::to_chars(raw,raw+sizeof raw,magnitude,std::chars_format::scientific,36).ptr;
        auto marker=std::find(raw,end,'e');
        double decimal=0;
        std::from_chars(raw,marker,decimal);
        int power=0;
        const double binary=std::frexp(magnitude,&power);
        double upper=std::ldexp(decimal/binary,-54);
        double lower=binary==0.5 ? upper*0.5 : upper;
        for (int count=1;count<=std::numeric_limits<double>::max_digits10;++count) {
            // Measure both distances directly to avoid cancellation near
            // a decimal boundary. The first representable prefix wins.
            double down=0,up=0;
            for (auto p=marker;p>raw+count+1;) {
                auto digit=*(--p)-'0';
                down=(digit+down)*0.1;
                up=(9-digit+up)*0.1;
            }
            if (down<=lower || up<=upper) {
                std::string text(raw,count==1 ? 1 : count+1);
                if (up<=upper && (down>lower || up<down)) {
                    auto pos=text.find_last_not_of("9.");
                    if (pos==std::string::npos) {
                        int exponent=0;
                        std::from_chars(marker+1,end,exponent);
                        return std::string(value<0 ? "-1e" : "1e")+std::to_string(exponent+1);
                    }
                    ++text[pos];
                    text.resize(pos+1);
                }
                if (value<0) text.insert(0,1,'-');
                return text.append(marker,end);
            }
            lower*=10;
            upper*=10;
        }
        auto fallback=std::to_chars(raw,raw+sizeof raw,value,std::chars_format::scientific);
        return std::string(raw,fallback.ptr);
    }
    uint64_t numberRadix(uint64_t atom,int radix) {
        double value=asNumber(atom);
        if (radix==10 || !std::isfinite(value)) return makeString(toStringSlow(atom));
        if (radix<2 || radix>36) {
            as3rt_raise_error("RangeError","Error #1003: The radix argument must be between 2 and 36");
            return pack(5,0);
        }
        // Non-decimal Flash conversions discard the fraction. Keep uint
        // positive even when the high bit is set (e.g. ARGB pixels).
        double magnitude=std::trunc(std::abs(value));
        if (magnitude<1) return makeString("0");
        char buffer[1026];
        auto end=buffer+sizeof buffer;
        if (magnitude<0x1p53) {
            auto start=buffer;
            if (value<0) *start++='-';
            auto p=std::to_chars(start,end,uint64_t(magnitude),radix);
            return makeString(std::string(buffer,p.ptr));
        }
        // AVM2 repeatedly divides a double. Above 2^53 the intermediate
        // product is rounded before subtraction, unlike integer arithmetic.
        auto start=end;
        while (magnitude>=1) {
            auto next=std::floor(magnitude/radix);
            const volatile double product=next*radix;
            double remainder=magnitude-product;
            int digit=remainder>=-2147483648. && remainder<2147483648. ? int(remainder) : 0;
            *--start=char((remainder<10 ? '0' : 'a'-10)+uint32_t(digit));
            magnitude=next;
        }
        if (value<0) *--start='-';
        return makeString(std::string(start,end));
    }

    uint64_t numberFormat(uint64_t atom,int precision,bool exponential) {
        if (precision<(exponential ? 0 : 1) || precision>(exponential ? 20 : 21)) {
            as3rt_raise_error("RangeError","Error #1002: Number precision is out of range");
            return pack(5,0);
        }
        const int count=exponential ? precision+1 : precision;
        double value=asNumber(atom);
        if (!std::isfinite(value)) return makeString(toStringSlow(atom));
        if (!value) {
            // AIR represents the all-zero decimal mantissa with exponent
            // -16. With no fractional digits it carries into the next one.
            if (!exponential) return makeString("0."+std::string(precision,'0'));
            return makeString(precision ? "0."+std::string(precision,'0')+"e-16" : "1e-15");
        }
        // Extract the exact binary64 significand as decimal digits. The
        // largest exact significand (subnormals included) needs 767 digits.
        // This avoids a second rounding at the requested decimal boundary.
        char raw[792];
        auto end=std::to_chars(raw,raw+sizeof raw,std::abs(value),
                               std::chars_format::scientific,768);
        if (end.ec!=std::errc{}) return makeString(toStringSlow(atom));
        auto mark=std::find(raw,end.ptr,'e');
        int exponent=0;
        std::from_chars(mark+2,end.ptr,exponent);
        if (mark[1]=='-') exponent=-exponent;
        auto digits=std::string(1,raw[0])+std::string(raw+2,raw+count+1);
        bool scientific=exponential || exponent>=count;
        // toExponential truncates the mantissa in AIR. toPrecision rounds
        // the retained digits, including exact ties, away from zero.
        bool overflow=false;
        if (!exponential && raw[count+1]>='5') {
            int i=count-1;
            while (i>=0 && digits[i]=='9') digits[i--]='0';
            if (i>=0) ++digits[i];
            else overflow=true;
        }
        std::string result=value<0 ? "-" : "";
        if (scientific) {
            if (overflow) {
                ++exponent;
                digits=count==1 ? "1" : "0.";
            } else if (count>1) digits.insert(1,1,'.');
            result+=digits;
            if (exponent) result+=(exponent>0 ? "e+" : "e")+std::to_string(exponent);
        } else {
            const auto decimalPlaces=std::max(0,count-exponent-1);
            if (overflow) digits.insert(0,1,'1');
            if (decimalPlaces) {
                if (digits.size()<=size_t(decimalPlaces))
                    digits.insert(0,size_t(decimalPlaces)+1-digits.size(),'0');
                digits.insert(digits.size()-decimalPlaces,1,'.');
            }
            result+=digits;
        }
        return makeString(result);
    }
