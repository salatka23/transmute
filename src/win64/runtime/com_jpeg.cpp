#include "win64/runtime/com_wic.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

namespace transmute::win64::imaging {
namespace {
using Byte=std::uint8_t;
using Bytes=std::span<const Byte>;
using Word=std::uint32_t;
Word be16(Bytes bytes,std::size_t offset) { return Word(bytes[offset])*256+bytes[offset+1]; }

// ITU-T T.81 Annexes B, C and F. Some platform decoders recover a partial
// image from a truncated scan. Validate the complete entropy stream before
// passing any bytes to ImageIO, without allocating coefficient buffers.
struct Bits {
    Bytes data;
    std::size_t pos;
    unsigned current{},remaining{};

    bool next(unsigned& bit) {
        if (!remaining) {
            if (pos>=data.size()) return false;
            current=data[pos++];
            if (current==0xff && (pos>=data.size() || data[pos++]!=0)) return false;
            remaining=8;
        }
        bit=(current>>--remaining)&1;
        return true;
    }
    bool skip(unsigned count) {
        unsigned value{};
        for (unsigned i=0;i<count;++i) if (!next(value)) return false;
        return true;
    }
    bool boundary() {
        const auto mask=(1u<<remaining)-1;
        remaining=0;
        return (current&mask)==mask;
    }
    bool restart(unsigned index) {
        if (!boundary() || pos>=data.size() || data[pos]!=0xff) return false;
        while (pos<data.size() && data[pos]==0xff) ++pos;
        return pos<data.size() && data[pos++]==0xd0+(index&7);
    }
};

struct Huffman {
    std::array<unsigned,16> first{},count{},base{};
    Bytes symbols;
    bool build(Bytes& data,bool ac) {
        if (data.size()<16) return false;
        unsigned code=0,total=0;
        for (unsigned i=0;i<16;++i) {
            first[i]=code;
            base[i]=total;
            total+=(count[i]=data[i]);
            code+=count[i];
            if (code>=(2u<<i)) return false; // all-ones is reserved for padding
            code*=2;
        }
        if (!total || total>256 || data.size()<16+total) return false;
        symbols=data.subspan(16,total);
        data=data.subspan(16+total);
        for (auto value : symbols) {
            if (!ac && value>11) return false;
            if (ac && ((value&15)>10 || (!(value&15) && value && value!=0xf0))) return false;
        }
        return true;
    }
    bool symbol(Bits& bits,unsigned& value) const {
        unsigned code=0,bit=0;
        for (unsigned i=0;i<16;++i) {
            if (!bits.next(bit)) return false;
            code=code*2+bit;
            if (code>=first[i] && code-first[i]<count[i]) {
                value=symbols[base[i]+code-first[i]];
                return true;
            }
        }
        return false;
    }
};

struct Channel {
    unsigned id{},h{},v{},q{};
    bool done{};
};
struct Selector {
    const Huffman& dc;
    const Huffman& ac;
    unsigned blocks{};
    bool block(Bits& bits) const {
        unsigned value{};
        if (!dc.symbol(bits,value) || !bits.skip(value)) return false;
        for (unsigned coefficient=1;coefficient<64;) {
            if (!ac.symbol(bits,value)) return false;
            if (!value) return true;
            coefficient+=1+(value>>4);
            if (coefficient>64 || !bits.skip(value&15)) return false;
        }
        return true;
    }
};

struct Reader {
    Bytes data;
    Jpeg image;
    std::array<Channel,3> frame{};
    std::array<bool,4> quant{};
    std::array<Huffman,4> dc{},ac{};
    unsigned max_h{},max_v{},interval{};
    std::size_t pos{2};
    explicit Reader(Bytes data) : data(data) {}

    Decode header(Bytes bytes) {
        if (bytes.size()<6 || image.width) return Decode::Malformed;
        image.height=be16(bytes,1);
        image.width=be16(bytes,3);
        image.components=bytes[5];
        if (!image.width || !image.height || bytes.size()!=6+image.components*3) return Decode::Malformed;
        if (image.width>dimension_limit || image.height>dimension_limit ||
            image.width>pixel_limit/4/image.height) return Decode::TooLarge;
        if (bytes[0]!=8 || (image.components!=1 && image.components!=3)) return Decode::Unsupported;
        unsigned blocks{};
        for (unsigned i=0;i<image.components;++i) {
            auto& channel=frame[i];
            channel.id=bytes[6+3*i];
            channel.h=bytes[7+3*i]>>4;
            channel.v=bytes[7+3*i]&15;
            channel.q=bytes[8+3*i];
            if (!channel.h || !channel.v || channel.h>4 || channel.v>4 || channel.q>3) return Decode::Malformed;
            for (unsigned j=0;j<i;++j) if (frame[j].id==channel.id) return Decode::Malformed;
            max_h=std::max(channel.h,max_h);
            max_v=std::max(channel.v,max_v);
            blocks+=channel.h*channel.v;
        }
        if (blocks>10) return Decode::Malformed;
        if (image.components==3 && (frame[0].id!=1 || frame[1].id!=2 || frame[2].id!=3))
            return Decode::Unsupported;
        return Decode::Success;
    }

    bool table(Bytes bytes,bool huffman) {
        if (bytes.empty()) return false;
        while (!bytes.empty()) {
            const unsigned id=bytes[0]&15,kind=bytes[0]>>4;
            bytes=bytes.subspan(1);
            if (id>3) return false;
            if (huffman) {
                if (kind>1 || !(kind ? ac : dc)[id].build(bytes,kind!=0)) return false;
            } else {
                if (kind || bytes.size()<64 || std::ranges::any_of(bytes.first(64),[](Byte x) { return !x; }))
                    return false;
                quant[id]=true;
                bytes=bytes.subspan(64);
            }
        }
        return true;
    }

    bool scan(Bytes bytes) {
        if (bytes.empty() || !image.components) return false;
        const auto n=unsigned(bytes[0]);
        if (!n || n>image.components || bytes.size()!=4+2*n ||
            bytes[1+2*n]!=0 || bytes[2+2*n]!=63 || bytes[3+2*n]!=0) return false;
        std::vector<Selector> selectors;
        unsigned h=1,v=1;
        for (unsigned i=0;i<n;++i) {
            const auto code=bytes[2+i*2];
            if ((code>>4)>3 || (code&15)>3) return false;
            const auto& d=dc[code>>4];
            const auto& a=ac[code&15];
            if (d.symbols.empty() || a.symbols.empty()) return false;
            unsigned index=0;
            while (index<image.components && frame[index].id!=bytes[1+i*2]) ++index;
            if (index==image.components) return false;
            auto& channel=frame[index];
            if (channel.done || !quant[channel.q]) return false;
            channel.done=true;
            selectors.push_back({d,a,n==1 ? 1u : channel.h*channel.v});
            if (n==1) { h=channel.h; v=channel.v; }
        }
        const unsigned columns=(image.width*h+8*max_h-1)/(8*max_h);
        const unsigned rows=(image.height*v+8*max_v-1)/(8*max_v);
        Bits bits{data,pos};
        for (unsigned i=0;i<columns*rows;++i) {
            if (interval && i && !(i%interval) && !bits.restart(i/interval-1)) return false;
            for (const auto& selector : selectors)
                for (unsigned b=0;b<selector.blocks;++b) if (!selector.block(bits)) return false;
        }
        pos=bits.pos;
        return bits.boundary();
    }

    Decode parse() {
        // JFIF 1.02, section 4. Strip APP/COM content including Exif, ICC,
        // external references, thumbnails and private metadata. Preserve only
        // physical density. There is no host path or URL decoding here.
        image.bytes={0xff,0xd8,0xff,0xe0,0,16,'J','F','I','F',0,1,1,1,0,96,0,96,0,0};
        unsigned markers{};
        while (pos<data.size()) {
            if (++markers>8192) return Decode::TooLarge;
            if (data[pos]!=0xff) return Decode::Malformed;
            while (pos<data.size() && data[pos]==0xff) ++pos;
            if (pos>=data.size()) return Decode::Malformed;
            const auto code=data[pos++];
            if (code==0xd9) {
                if (pos!=data.size() || !image.components) return Decode::Malformed;
                for (unsigned i=0;i<image.components;++i) if (!frame[i].done) return Decode::Malformed;
                image.bytes.push_back(0xff);
                image.bytes.push_back(0xd9);
                return image.bytes.size()>encoded_limit ? Decode::TooLarge : Decode::Success;
            }
            if (!code || (code>=0xd0 && code<=0xd8) || data.size()-pos<2) return Decode::Malformed;
            const auto start=pos-2,length=std::size_t(be16(data,pos));
            if (length<2 || length>data.size()-pos) return Decode::Malformed;
            const auto payload=data.subspan(pos+2,length-2);
            pos+=length;
            if (code==0xe0 && payload.size()>=5 && !std::memcmp(payload.data(),"JFIF\0",5)) {
                if (payload.size()<14 || payload[7]>2 || payload.size()<14u+3u*payload[12]*payload[13])
                    return Decode::Malformed;
                const auto x=be16(payload,8),y=be16(payload,10);
                if (payload[7] && x && y) {
                    const auto scale=payload[7]==1 ? 1.0 : 2.54;
                    image.dpi_x=x*scale;
                    image.dpi_y=y*scale;
                    std::copy_n(payload.begin()+7,5,image.bytes.begin()+13);
                }
                continue;
            }
            if (code==0xee && payload.size()>=12 && !std::memcmp(payload.data(),"Adobe",5) && payload[11]!=1)
                return Decode::Unsupported;
            if (code==0xfe || (code>=0xe0 && code<=0xef)) continue;
            if (code==0xc0) {
                const auto status=header(payload);
                if (status!=Decode::Success) return status;
            } else if (code==0xdc || (code>=0xc1 && code<=0xcf && code!=0xc4)) {
                return Decode::Unsupported;
            } else if (code==0xc4 || code==0xdb) {
                if (!table(payload,code==0xc4)) return Decode::Malformed;
            } else if (code==0xdd) {
                if (payload.size()!=2) return Decode::Malformed;
                interval=be16(payload,0);
            } else if (code==0xda) {
                if (!scan(payload)) return Decode::Malformed;
            } else return Decode::Unsupported;
            image.bytes.insert(image.bytes.end(),data.begin()+start,data.begin()+pos);
        }
        return Decode::Malformed;
    }
};
} // namespace

Decode validate_jpeg(Bytes data,Jpeg& output) {
    if (data.size()<2 || data[0]!=0xff || data[1]!=0xd8) return Decode::Unknown;
    if (data.size()>encoded_limit) return Decode::TooLarge;
    Reader reader(data);
    const auto status=reader.parse();
    if (status==Decode::Success) output=std::move(reader.image);
    return status;
}

} // namespace transmute::win64::imaging
