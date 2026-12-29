// Included inside Runtime. Number(String) and parseFloat share this reader.
    static double decimalPower(unsigned exponent) {
        double factor=10, value=1;
        while (exponent) {
            if (exponent&1) value*=factor;
            exponent>>=1;
            if (exponent) factor*=factor;
        }
        return value;
    }
    static double scaledInteger(std::string_view digits,double factor) {
        // The long-significand path multiplies integers before rounding
        // the product to a Number. The power itself is already a double.
        // Both factors have at most 309 digits. Each column receives at
        // most 309 * 81 plus the carry from the preceding column.
        char multiplier[310];
        const auto scale=std::to_chars(multiplier,multiplier+sizeof multiplier,
                                       factor,std::chars_format::fixed,0);
        if (scale.ec!=std::errc{}) return INFINITY;
        auto count=size_t(scale.ptr-multiplier);
        if (digits.size()+count>310) return INFINITY;
        unsigned columns[310]={};
        for (size_t a=0;a<digits.size();++a)
            for (size_t b=0;b<count;++b)
                columns[a+b+1]+=(digits[a]-'0')*(multiplier[b]-'0');
        auto length=digits.size()+count;
        for (size_t n=length-1;n>0;--n) {
            columns[n-1]+=columns[n]/10;
            multiplier[n]=char('0'+columns[n]%10);
        }
        multiplier[0]=char('0'+columns[0]);
        double n=0;
        auto r=std::from_chars(multiplier,multiplier+length,n);
        return r.ec==std::errc{} ? n : INFINITY;
    }
    static double decimalValue(std::string_view literal,double parsed) {
        const bool negative=literal.front()=='-';
        if (negative || literal.front()=='+') literal.remove_prefix(1);
        const auto separator=literal.find_first_of(".eE");
        if (separator==std::string_view::npos) return parsed;
        auto marker=literal.find_first_of("eE",separator);
        auto head=literal.substr(0,marker);
        const auto fraction=literal[separator]=='.' ? head.size()-separator-1 : 0;
        int64_t exponent=0;
        if (marker!=std::string_view::npos) {
            size_t i=marker+1;
            bool inverse=literal[i]=='-';
            if (inverse || literal[i]=='+') ++i;
            for (;i<literal.size() && exponent<INT64_C(10000000000);++i)
                exponent=exponent*10+(literal[i]-'0');
            if (inverse) exponent=-exponent;
        }
        exponent-=int64_t(fraction);
        if (!exponent) return parsed;
        const bool wide=head.size()-(literal[separator]=='.')>=16;
        if (wide && exponent>0 && exponent<=22) return parsed; // exact 10^n
        char storage[309];
        size_t length=0;
        for (char c:head) {
            if (c=='.' || (length==0 && c=='0')) continue;
            if (length==sizeof storage) return parsed;
            storage[length++]=c;
        }
        double n=0;
        if (length && std::from_chars(storage,storage+length,n).ec!=std::errc{}) return parsed;
        if (wide && exponent>0) {
            // AIR converts a non-finite scaling factor through its
            // integer path as 2^10. Short inputs instead use IEEE multiply.
            if (exponent>308) n*=1024;
            else if (length) n=scaledInteger({storage,length},decimalPower(unsigned(exponent)));
        } else if (exponent>0) {
            n*=exponent>308 ? INFINITY : decimalPower(unsigned(exponent));
        } else if (exponent>=-307) {
            n/=decimalPower(unsigned(-exponent));
        } else {
            // Split at 10^307. Round the normalized quotient first, then
            // round into the subnormal range (observable via ByteArray).
            n=exponent < -615 ? 0 : n/decimalPower(unsigned(-exponent-307));
            n=std::ldexp(n/std::ldexp(decimalPower(307),-54),-54);
        }
        return negative ? -n : n;
    }
