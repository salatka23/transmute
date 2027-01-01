#include "win64/runtime/com.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/com_file.hpp"
#include "win64/runtime/com_wic.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {
using Byte=std::uint8_t;
using Word=std::uint32_t;
using Guid=std::array<Byte,16>;
constexpr Guid id(Word a,unsigned b,unsigned c,Va tail) {
    Guid value{Byte(a),Byte(a>>8),Byte(a>>16),Byte(a>>24),Byte(b),Byte(b>>8),Byte(c),Byte(c>>8)};
    for (unsigned i=0;i<8;++i) value[8+i]=Byte(tail>>(56-8*i));
    return value;
}
constexpr Guid wic_id(Word value) { return id(value,0xa8f2,0x4877,0xba0afd2b6645fb94); }
constexpr Guid pixel_id(Byte value) { return id(0x6fddc324,0x4e03,0x4bfe,0xb1853d77768dc900|value); }
constexpr Guid unknown=id(0,0,0,0xc000000000000046);
constexpr Guid imaging_class=id(0xcacaf262,0x9370,0x4615,0xa13b9f5539da4c0a);
constexpr Guid imaging_factory=id(0xec5ec8a9,0xc395,0x4314,0x9c7754d7a935ff70);
constexpr Guid source_id=wic_id(0x120);
constexpr Guid png=id(0x1b7cfaf4,0x713f,0x473c,0xbbcd6137425faeaf);
constexpr Guid bmp=id(0x0af1d87e,0xfcfe,0x4188,0xbdeba7906471cbe3);
constexpr Guid jpeg=id(0x19e4a5aa,0x5662,0x4fc5,0xa0c01758028e1057);
constexpr Guid microsoft=id(0xf0e749ca,0xedef,0x4589,0xa73aee0e626a2a2b);

enum class Kind { Factory, Decoder, Frame, Bitmap, Converter, Lock, Encoder, EncodeFrame };
constexpr Guid interfaces[]{imaging_factory,id(0x9edde9e7,0x8dee,0x47ea,0x99dfe6faf2ed44bf),
                            id(0x3b16811b,0x6a43,0x4ec9,0xa8133d930c13b940),
                            wic_id(0x121),wic_id(0x301),wic_id(0x123),wic_id(0x103),wic_id(0x105)};
constexpr Word slots[]{28,14,11,11,10,7,13,14};
constexpr std::string_view prefix="COM.WIC.";

// https://learn.microsoft.com/windows/win32/wic/-wic-codec-error-codes
constexpr Word invalid=0x80070057, bad_pointer=0x80004003, no_interface=0x80004002;
constexpr Word not_implemented=0x80004001, no_memory=0x8007000e, wrong_state=0x88982f04;
constexpr Word not_initialized=0x88982f0c, already_locked=0x88982f0d, no_palette=0x88982f45;
constexpr Word no_component=0x88982f50, too_large=0x88982f51, bad_image=0x88982f60;
constexpr Word no_frame=0x88982f62, read_error=0x88982f72, bad_format=0x88982f80;
constexpr Word unsupported=0x88982f81, insufficient=0x88982f8c;
constexpr Word write_error=0x88982f71;

// https://learn.microsoft.com/windows/win32/wic/-wic-codec-native-pixel-formats
struct Format {
    Guid id;
    Word bytes;
    bool rgb,premultiplied;
    bool reserved{};
};
constexpr Format formats[]{
    {pixel_id(15),4,false,false}, {pixel_id(16),4,false,true},
    {id(0xf5c7ad2d,0x6a8d,0x43dd,0xa7a8a29935261ae9),4,true,false},
    {pixel_id(12),3,false,false}, {pixel_id(13),3,true,false},
    {pixel_id(14),4,false,false,true}, {pixel_id(8),1,false,false},
    {id(0x3cc4a650,0xa527,0x4d37,0xa9163142c7ebedba),4,true,true},       // 32bppPRGBA
    {id(0xd98c6b95,0x3efe,0x47d6,0xbb25eb1748ab0cf1),4,true,false,true}  // 32bppRGB
};
constexpr auto& bgr24=formats[3];
constexpr auto& bgr32=formats[5];
constexpr auto& gray8=formats[6];
const Format* format(const Guid& value) {
    for (const auto& entry : formats) if (entry.id==value) return &entry;
    return nullptr;
}

void convert(const Format& input,const Format& output,const Byte* from,Byte* to,Word width) {
    for (Word x=0;x<width;++x,from+=input.bytes,to+=output.bytes) {
        const unsigned alpha=input.bytes==4 && !input.reserved ? from[3] : 255;
        unsigned luma{};
        for (unsigned channel=0;channel<3;++channel) {
            unsigned sample=input.bytes==1 ? from[0] : from[input.rgb==output.rgb ? channel : 2-channel];
            if (input.premultiplied && !output.premultiplied)
                sample=alpha ? std::min(255u,(sample*255+alpha/2)/alpha) : 0;
            if (!input.premultiplied && output.premultiplied) sample=(sample*alpha+127)/255;
            if (output.bytes==1) luma+=sample*(channel==0 ? 114u : channel==1 ? 587u : 299u);
            else to[channel]=Byte(sample);
        }
        if (output.bytes==1) to[0]=Byte((luma+500)/1000);
        if (output.bytes==4) to[3]=output.reserved ? 0 : Byte(alpha);
    }
}

struct Rect { std::int32_t x,y,width,height; };
struct Bitmap {
    VirtualMemory& vm;
    const Format& format;
    // Filename-based decoders keep a read share while an image is in use,
    // including when a frame outlives the original decoder interface.
    std::shared_ptr<File> backing;
    Guid container=png;
    Word width,height,stride;
    Va address;
    double dpi_x{96},dpi_y{96};
    Word readers{};
    bool writer{};
    Bitmap(VirtualMemory& vm,const Format& format,Word w,Word h,Word pitch)
        : vm(vm),format(format),width(w),height(h),stride(pitch),address(vm.allocate(Va(h)*pitch,true)) {}
    ~Bitmap() { if (address) vm.release(address); }
    bool region(Memory& memory,Va pointer,Rect& out) const {
        out=pointer ? memory.read<Rect>(pointer) : Rect{0,0,int(width),int(height)};
        return out.x>=0 && out.y>=0 && out.width>0 && out.height>0 &&
               Word(out.x)<width && Word(out.y)<height &&
               Word(out.width)<=width-Word(out.x) && Word(out.height)<=height-Word(out.y);
    }
    Va start(const Rect& rect) const {
        return address+Va(rect.y)*stride+Va(rect.x)*format.bytes;
    }
};
struct Encoding;
struct Object {
    VirtualMemory& vm;
    Kind kind;
    Va self{};
    Word refs{1};
    std::shared_ptr<Bitmap> pixels;
    std::shared_ptr<Encoding> encoding;
    const Format* output{};
    Rect area{};
    Word flags{};
    Object(VirtualMemory& vm,Kind kind) : vm(vm),kind(kind) {}
    ~Object() { if (self) vm.release(self); }
    bool source() const { return kind==Kind::Bitmap || kind==Kind::Frame || kind==Kind::Converter; }
};
struct Scratch {
    VirtualMemory& vm;
    Va address;
    ~Scratch() { if (address) vm.release(address); }
};

Va required(Word stride,Word rows,Word row_bytes) { return Va(stride)*(rows-1)+row_bytes; }
bool dimensions(Word width,Word height) {
    return width && height && width<=imaging::dimension_limit && height<=imaging::dimension_limit;
}
bool resolution(double x,double y) {
    constexpr double limit=UINT32_MAX*0.0254; // PNG pHYs has unsigned 32-bit samples per metre
    return x>0 && y>0 && x<=limit && y<=limit;
}

// https://learn.microsoft.com/windows/win32/api/wincodec/nf-wincodec-iwicbitmapencoder-commit
// The frame and its encoder share one retained guest IStream. They may be
// released in either order, even while that stream is inside Write or AddRef.
struct Encoding {
    VirtualMemory& vm;
    Guid container;
    Va stream{};
    Word owners{1},rows{};
    bool created{},initialized{},frame_done{},finished{},busy{};
    const Format* input{};
    imaging::Image image;
    double dpi_x{},dpi_y{};
    Encoding(VirtualMemory& vm,const Guid& container) : vm(vm),container(container) {}

    void cleanup(Call& c,std::unique_lock<std::mutex>& lock) {
        if (busy || owners || !stream) return;
        const auto target=std::exchange(stream,0);
        const auto drop=c.memory.read<Va>(c.memory.read<Va>(target)+16);
        lock.unlock();
        if (drop) c.callback(drop,std::array{target});
    }

    template<class Action>
    Word outside(Call& c,std::unique_lock<std::mutex>& lock,Action action) {
        busy=true;
        lock.unlock();
        Word hr;
        try { hr=action(); }
        catch (...) {
            lock.lock();
            busy=false;
            cleanup(c,lock);
            throw;
        }
        lock.lock();
        busy=false;
        cleanup(c,lock);
        return hr;
    }

    Word initialize(Call& c,std::unique_lock<std::mutex>& lock) {
        if (stream) return wrong_state;
        const auto target=c.arg(1);
        if (!target || Word(c.arg(2))>2) return invalid;
        const auto table=c.memory.read<Va>(target);
        const auto retain=c.memory.read<Va>(table+8);
        if (!retain || !c.memory.read<Va>(table+16) || !c.memory.read<Va>(table+32)) return invalid;
        const auto hr=outside(c,lock,[&] {
            c.callback(retain,std::array{target});
            stream=target;
            return 0u;
        });
        return owners ? hr : wrong_state;
    }

    Word commit(Call& c) {
        std::vector<Byte> encoded;
        const auto x=dpi_x ? dpi_x : 96,y=dpi_y ? dpi_y : 96;
        const auto status=container==bmp ? imaging::encode_bmp(image,x,y,input==&bgr32,encoded)
                         : container==jpeg ? imaging::encode_jpeg(image,x,y,input==&gray8,encoded)
                                         : imaging::encode_png(image,x,y,encoded);
        switch (status) {
        case imaging::Encode::Invalid: return invalid;
        case imaging::Encode::TooLarge: return too_large;
        case imaging::Encode::Failure: return bad_image;
        case imaging::Encode::Success: break;
        }
        constexpr Va chunk=65536;
        Scratch scratch{vm,vm.allocate(chunk+8)};
        if (!scratch.address) return no_memory;
        const auto write=c.memory.read<Va>(c.memory.read<Va>(stream)+32);
        if (!write) return invalid;
        // A short write is terminal. Retrying could silently append an
        // extra image header after the already accepted byte prefix.
        finished=true;
        // The stream callback can retain the encoder and frame indefinitely.
        // Once committed, neither can refer to the uncompressed frame again.
        std::vector<Byte>().swap(image.bgra);
        for (Va offset=0;offset<encoded.size();) {
            const auto count=std::min<Va>(chunk,encoded.size()-offset);
            c.memory.write<Word>(scratch.address,0);
            c.memory.write(scratch.address+8,encoded.data()+offset,count);
            const std::array args{stream,scratch.address+8,count,scratch.address};
            const auto hr=Word(c.callback(write,args));
            if (hr>>31) return hr;
            if (c.memory.read<Word>(scratch.address)!=count) return write_error;
            offset+=count;
        }
        return 0;
    }

    Word pixels(Call& c) {
        if (!input || !image.width) return wrong_state;
        const auto lines=Word(c.arg(1)),pitch=Word(c.arg(2)),capacity=Word(c.arg(3));
        const auto data=c.arg(4);
        const auto row_bytes=image.width*input->bytes;
        if (!data || !lines || lines>image.height-rows || pitch<row_bytes) return invalid;
        const auto size=required(pitch,lines,row_bytes);
        if (capacity<size) return insufficient;
        if (data>UINT64_MAX-size) return invalid;
        std::vector<Byte> row(row_bytes);
        image.bgra.resize(4*image.width*image.height);
        for (Word y=0;y<lines;++y) {
            c.memory.read(data+Va(y)*pitch,row.data(),row_bytes);
            convert(*input,formats[0],row.data(),image.bgra.data()+4*(rows+y)*image.width,image.width);
        }
        rows+=lines;
        return 0;
    }
    Word source(Call& c,Va from,Va rectangle);
};

// https://learn.microsoft.com/windows/win32/api/wincodec/nf-wincodec-iwicbitmapframeencode-writesource
// Use the public IWICBitmapSource vtable even for a guest-provided source.
// Stream scanline groups through a fixed-size guest scratch area, publishing
// new dimensions and the row cursor only after every callback succeeded.
Word Encoding::source(Call& c,Va from,Va rectangle) {
    if (!from) return invalid;
    constexpr Word capacity=65536;
    Scratch temp{vm,vm.allocate(capacity+64)};
    if (!temp.address) return no_memory;
    const auto out=temp.address;
    auto& m=c.memory;
    const auto table=m.read<Va>(from);
    const auto size=m.read<Va>(table+24),pixel=m.read<Va>(table+32);
    const auto resolution_fn=m.read<Va>(table+40),copy=m.read<Va>(table+56);
    if (!size || !pixel || !copy) return invalid;
    if (const auto hr=Word(c.callback(size,std::array{from,out,out+4}))) return hr;
    const auto w=m.read<Word>(out),h=m.read<Word>(out+4);
    if (!dimensions(w,h)) return too_large;
    const auto area=rectangle ? m.read<Rect>(rectangle) : Rect{0,0,int(w),int(h)};
    if (area.x<0 || area.y<0 || area.width<=0 || area.height<=0 || Word(area.x)>=w || Word(area.y)>=h ||
        Word(area.width)>w-Word(area.x) || Word(area.height)>h-Word(area.y)) return invalid;
    const auto width=Word(area.width),lines=Word(area.height);
    const auto height=image.height ? image.height : lines;
    if ((image.width && image.width!=width) || lines>height-rows) return invalid;
    if (width>imaging::pixel_limit/4/height) return too_large;
    if (const auto hr=Word(c.callback(pixel,std::array{from,out}))) return hr;
    const auto source_format=format(m.read<Guid>(out));
    if (!source_format) return bad_format;
    double x=dpi_x,y=dpi_y;
    if (!x && resolution_fn) {
        if (const auto hr=Word(c.callback(resolution_fn,std::array{from,out,out+8}))) return hr;
        x=m.read<double>(out);
        y=m.read<double>(out+8);
        if (!resolution(x,y)) return invalid;
    }
    const auto stride=width*source_format->bytes;
    std::vector<Byte> row(stride);
    image.bgra.resize(4*width*height);
    for (Word line=0;line<lines;) {
        const auto count=std::min(lines-line,capacity/stride);
        m.write(out,Rect{area.x,area.y+int(line),area.width,int(count)});
        const std::array<Va,5> args{from,out,stride,stride*count,out+64};
        if (const auto hr=Word(c.callback(copy,args))) return hr;
        for (Word n=0;n<count;++n) {
            m.read(out+64+n*stride,row.data(),stride);
            convert(*source_format,formats[0],row.data(),image.bgra.data()+4*(rows+line+n)*width,width);
        }
        line+=count;
    }
    image.width=width;
    image.height=height;
    rows+=lines;
    if (!input) input=source_format;
    dpi_x=x;
    dpi_y=y;
    return 0;
}

// https://learn.microsoft.com/windows/win32/api/wincodec/nf-wincodec-iwicbitmapsource-copypixels
// Only write the requested pixels. In particular the last scanline need not
// include the caller's stride padding. Validate every row before the first store.
Word copy_pixels(Call& c,const Bitmap& pixels,const Format& output) {
    if (pixels.writer) return already_locked;
    auto& m=c.memory;
    Rect area{};
    if (!pixels.region(m,c.arg(1),area)) return invalid;
    const auto stride=Word(c.arg(2)), capacity=Word(c.arg(3));
    const auto out=c.arg(4);
    const auto row_bytes=Word(area.width)*output.bytes;
    if (!out || stride<row_bytes) return invalid;
    const auto bytes=required(stride,area.height,row_bytes);
    if (capacity<bytes) return insufficient;
    if (out>UINT64_MAX-bytes) return invalid;
    for (int y=0;y<area.height;++y) m.check_write(out+Va(y)*stride,row_bytes);
    const auto first=pixels.start(area);
    const auto input_bytes=area.width*pixels.format.bytes;
    std::vector<Byte> row(input_bytes),converted;
    const bool direct=&pixels.format==&output;
    if (!direct) converted.resize(row_bytes);
    for (int y=0;y<area.height;++y) {
        m.read(first+Va(y)*pixels.stride,row.data(),input_bytes);
        if (!direct) convert(pixels.format,output,row.data(),converted.data(),area.width);
        m.write(out+Va(y)*stride,direct ? row.data() : converted.data(),row_bytes);
    }
    return 0;
}
} // namespace

struct Com::Wic {
    Com& owner;
    VirtualMemory& vm;
    std::mutex mutex;
    std::array<Va,28> tokens{};
    std::map<Va,std::shared_ptr<Object>> objects;
    explicit Wic(Com& com) : owner(com),vm(com.vm_) {}

    Word publish(Memory& m,const std::shared_ptr<Object>& object,Va out) {
        const auto count=slots[unsigned(object->kind)];
        object->self=vm.allocate(8+count*8);
        const auto address=object->self;
        if (!address) return no_memory;
        m.write(address,address+8);
        m.write(address+8,tokens.data(),count*8);
        objects.emplace(address,object);
        try { m.write(out,address); }
        catch (...) { objects.erase(address); throw; }
        return 0;
    }
    Word create(Call& c,const Guid& iid,Va out) {
        if (iid!=unknown && iid!=imaging_factory) return no_interface;
        std::lock_guard lock(mutex);
        return publish(c.memory,std::make_shared<Object>(vm,Kind::Factory),out);
    }

    // Consume a caller-owned IStream synchronously. Read can be a guest
    // implementation that calls back into WIC. No object-table lock spans it.
    Word decode(Call& c,Va stream,std::shared_ptr<Bitmap>& bitmap) {
        constexpr Va chunk=65536;
        Scratch scratch{vm,vm.allocate(chunk+8)};
        if (!scratch.address) return no_memory;
        auto& m=c.memory;
        const auto read=m.read<Va>(m.read<Va>(stream)+3*sizeof(Va));
        if (!read) return invalid;
        std::vector<Byte> data;
        for (unsigned calls=0;;++calls) {
            if (calls>=8192) return read_error;
            m.write<Word>(scratch.address,0);
            const std::array args{stream,scratch.address+8,chunk,scratch.address};
            const auto hr=Word(c.callback(read,args));
            if (hr>>31) return hr;
            const auto count=m.read<Word>(scratch.address);
            if (count>chunk) return read_error;
            if (count>imaging::encoded_limit-data.size()) return too_large;
            const auto start=data.size();
            if (count) {
                data.resize(start+count);
                m.read(scratch.address+8,data.data()+start,count);
            }
            if (!count || hr==1) break;
        }
        return decode_bytes(m,std::move(data),bitmap);
    }

    // https://learn.microsoft.com/windows/win32/api/wincodec/nf-wincodec-iwicimagingfactory-createdecoderfromfilename
    // Opening for metadata changes must never truncate the encoded file.
    // Files enforces the same prefix and share policy as SHLWAPI streams.
    Word decode_file(Call& c,Va filename,Word access,std::shared_ptr<Bitmap>& bitmap) {
        if (!owner.files_ || !stream_files::valid_access(access)) return invalid;
        auto file=owner.files_->open(stream_files::name(c,filename),access|stream_files::read,1,3);
        const auto size=file->size();
        if (size>imaging::encoded_limit) return too_large;
        std::vector<Byte> data(size);
        for (std::size_t done=0;done<size;) {
            const auto received=file->read_at(data.data()+done,std::min<std::size_t>(size-done,65536),done);
            if (!received) return read_error;
            done+=received;
        }
        const auto hr=decode_bytes(c.memory,std::move(data),bitmap);
        if (!hr) bitmap->backing=std::move(file);
        return hr;
    }

    Word decode_bytes(Memory& m,std::vector<Byte> data,std::shared_ptr<Bitmap>& bitmap) {
        imaging::Surface decoded;
        auto container=bmp;
        auto status=imaging::decode_bmp(data,decoded);
        if (status==imaging::Decode::Unknown) {
            container=jpeg;
            status=imaging::decode_jpeg(data,decoded);
        }
        if (status==imaging::Decode::Unknown) {
            imaging::Image raster;
            container=png;
            status=imaging::decode_png(data,raster);
            decoded.layout=imaging::Layout::Bgra32;
            decoded.width=raster.width;
            decoded.height=raster.height;
            decoded.bytes=std::move(raster.bgra);
        }
        switch (status) {
        case imaging::Decode::Unknown: return no_component;
        case imaging::Decode::Malformed: return bad_image;
        case imaging::Decode::TooLarge: return too_large;
        case imaging::Decode::Unsupported: return unsupported;
        case imaging::Decode::Success: break;
        }
        // Release the compressed input before allocating the guest bitmap.
        std::vector<Byte>().swap(data);
        const auto& layout=decoded.layout==imaging::Layout::Bgr24 ? bgr24 :
                           decoded.layout==imaging::Layout::Gray8 ? gray8 :
                           decoded.layout==imaging::Layout::Bgr32 ? bgr32 : formats[0];
        bitmap=std::make_shared<Bitmap>(vm,layout,decoded.width,decoded.height,decoded.width*layout.bytes);
        if (!bitmap->address) return no_memory;
        bitmap->container=container;
        bitmap->dpi_x=decoded.dpi_x;
        bitmap->dpi_y=decoded.dpi_y;
        m.write(bitmap->address,decoded.bytes.data(),decoded.bytes.size());
        return 0;
    }

    Word factory(Call& c,unsigned slot,std::unique_lock<std::mutex>& lock) {
        auto& m=c.memory;
        if (slot==3 || slot==4) {
            const bool filename=slot==3;
            const auto input=c.arg(1),vendor=c.arg(2),out=c.arg(filename ? 5 : 4);
            if (!out) return invalid;
            m.write<Va>(out,0);
            if (!input || Word(c.arg(filename ? 4 : 3))>1) return invalid;
            if (vendor && m.read<Guid>(vendor)!=microsoft) return no_component;
            auto decoder=std::make_shared<Object>(vm,Kind::Decoder);
            lock.unlock();
            const auto hr=filename ? decode_file(c,input,Word(c.arg(3)),decoder->pixels)
                                   : decode(c,input,decoder->pixels);
            if (hr) return hr;
            lock.lock();
            return publish(m,decoder,out);
        }
        if (slot==8) {
            const auto vendor=c.arg(2),out=c.arg(3);
            if (!out) return invalid;
            m.write<Va>(out,0);
            if (!c.arg(1)) return invalid;
            const auto container=m.read<Guid>(c.arg(1));
            if ((container!=png && container!=bmp && container!=jpeg) ||
                (vendor && m.read<Guid>(vendor)!=microsoft)) return no_component;
            auto object=std::make_shared<Object>(vm,Kind::Encoder);
            object->encoding=std::make_shared<Encoding>(vm,container);
            return publish(m,object,out);
        }
        if (slot==14) {
            lock.unlock();
            return owner.create_wic_stream(m,c.arg(1));
        }
        if (slot==10) {
            const auto out=c.arg(1);
            if (!out) return invalid;
            m.write<Va>(out,0);
            return publish(m,std::make_shared<Object>(vm,Kind::Converter),out);
        }
        if (slot!=17 && slot!=20) return not_implemented;
        const bool memory=slot==20;
        const auto out=c.arg(memory ? 7 : 5);
        if (!out) return invalid;
        m.write<Va>(out,0);
        const auto width=Word(c.arg(1)),height=Word(c.arg(2));
        if (!c.arg(3) || !width || !height || (!memory && Word(c.arg(4))>2)) return invalid;
        if (!dimensions(width,height)) return too_large;
        const auto target=format(m.read<Guid>(c.arg(3)));
        if (!target) return bad_format;
        const auto row_bytes=width*target->bytes;
        const auto pitch=memory ? Word(c.arg(4)) : (row_bytes+3)&~3u;
        if (pitch<row_bytes) return invalid;
        if (Va(pitch)*height>imaging::pixel_limit) return too_large;
        if (memory) {
            const auto bytes=required(pitch,height,row_bytes);
            if (!c.arg(6) || c.arg(6)>UINT64_MAX-bytes) return invalid;
            if (Word(c.arg(5))<bytes) return insufficient;
        }
        auto object=std::make_shared<Object>(vm,Kind::Bitmap);
        object->pixels=std::make_shared<Bitmap>(vm,*target,width,height,pitch);
        if (!object->pixels->address) return no_memory;
        if (memory) {
            const auto src=c.arg(6);
            std::vector<Byte> row(row_bytes);
            for (Word y=0;y<height;++y) {
                m.read(src+Va(y)*pitch,row.data(),row_bytes);
                m.write(object->pixels->address+Va(y)*pitch,row.data(),row_bytes);
            }
        }
        return publish(m,object,out);
    }

    Word decoder(Call& c,const Object& object,unsigned slot) {
        auto& m=c.memory;
        if (slot==5) { m.write(c.arg(1),object.pixels->container); return 0; }
        if (slot==7) return no_palette;
        if (slot==11) return 0x88982f44; // WINCODEC_ERR_CODECNOTHUMBNAIL
        if (slot==12) { m.write<Word>(c.arg(1),1); return 0; }
        if (slot!=13) return not_implemented;
        const auto out=c.arg(2);
        if (!out) return invalid;
        m.write<Va>(out,0);
        if (Word(c.arg(1))) return no_frame;
        auto frame=std::make_shared<Object>(vm,Kind::Frame);
        frame->pixels=object.pixels;
        return publish(m,frame,out);
    }

    Word encode(Call& c,Object& object,unsigned slot,std::unique_lock<std::mutex>& lock) {
        auto& m=c.memory;
        auto& state=*object.encoding;
        if (state.busy) return wrong_state;
        if (object.kind==Kind::Encoder) {
            if (slot==4) { m.write(c.arg(1),state.container); return 0; }
            if (state.finished) return wrong_state;
            if (slot==3) return state.initialize(c,lock);
            if (slot==10) {
                const auto out=c.arg(1),options=c.arg(2);
                if (!out) return invalid;
                m.write<Va>(out,0);
                if (options) m.write<Va>(options,0);
                if (!state.stream) return not_initialized;
                if (state.created) return wrong_state;
                if (options) return not_implemented; // optional IPropertyBag2
                auto frame=std::make_shared<Object>(vm,Kind::EncodeFrame);
                frame->encoding=object.encoding;
                if (const auto hr=publish(m,frame,out)) return hr;
                ++state.owners;
                state.created=true;
                return 0;
            }
            if (slot!=11) return not_implemented;
            if (!state.frame_done) return wrong_state;
            return state.outside(c,lock,[&] { return state.commit(c); });
        }
        if (state.frame_done) return wrong_state;
        if (slot==3) {
            if (state.initialized) return wrong_state;
            if (c.arg(1)) return not_implemented;
            state.initialized=true;
            return 0;
        }
        if (!state.initialized) return not_initialized;
        if (slot==12) {
            if (!state.rows || state.rows!=state.image.height) return wrong_state;
            state.frame_done=true;
            return 0;
        }
        if (slot==10) return state.pixels(c);
        if (slot==11) {
            const auto source=c.arg(1),rectangle=c.arg(2);
            return state.outside(c,lock,[&] { return state.source(c,source,rectangle); });
        }
        if (state.rows) return wrong_state;
        if (slot==4) {
            const auto width=Word(c.arg(1)),height=Word(c.arg(2));
            if (!width || !height) return invalid;
            if (!dimensions(width,height) || width>imaging::pixel_limit/4/height) return too_large;
            state.image.width=width;
            state.image.height=height;
            return 0;
        }
        if (slot==5) {
            const auto x=c.fp<double>(1),y=c.fp<double>(2);
            if (!resolution(x,y)) return invalid;
            state.dpi_x=x;
            state.dpi_y=y;
            return 0;
        }
        if (slot==6) {
            if (!c.arg(1)) return invalid;
            const auto requested=format(m.read<Guid>(c.arg(1)));
            // Return the chosen format to the caller for conversion before WritePixels.
            const auto chosen=state.container==bmp ? (requested==&bgr32 ? &bgr32 : &bgr24) :
                              state.container==jpeg ? (requested==&gray8 ? &gray8 : &bgr24) :
                              requested && !requested->premultiplied && !requested->reserved &&
                              requested->bytes>=3 ? requested : &formats[0];
            m.write(c.arg(1),chosen->id);
            state.input=chosen;
            return 0;
        }
        return not_implemented;
    }

    Word converter(Call& c,Object& object,unsigned slot) {
        auto& m=c.memory;
        if (slot==9) {
            if (!c.arg(1) || !c.arg(2) || !c.arg(3)) return invalid;
            m.write<Word>(c.arg(3),format(m.read<Guid>(c.arg(1))) && format(m.read<Guid>(c.arg(2))));
            return 0;
        }
        if (slot!=8) return not_implemented;
        if (object.pixels) return wrong_state;
        const auto source=objects.find(c.arg(1));
        if (source==objects.end() || !source->second->source() || !c.arg(2)) return invalid;
        const auto& input=*source->second;
        if (!input.pixels) return not_initialized;
        if (input.output && input.output!=&input.pixels->format) return unsupported;
        const auto target=format(m.read<Guid>(c.arg(2)));
        if (!target) return bad_format;
        const auto threshold=c.fp<double>(5);
        if (!std::isfinite(threshold) || threshold<0 || threshold>100) return invalid;
        if (Word(c.arg(3)) || c.arg(4)) return unsupported;
        // Hold the bitmap itself so future writes are visible even when the
        // source interface has been released by the caller.
        object.pixels=input.pixels;
        object.output=target;
        return 0;
    }

    Word bitmap(Call& c,Object& object,unsigned slot) {
        auto& pixels=*object.pixels;
        if (slot==10) {
            const auto x=c.fp<double>(1),y=c.fp<double>(2);
            if (!std::isfinite(x) || !std::isfinite(y) || x<=0 || y<=0) return invalid;
            pixels.dpi_x=x;
            pixels.dpi_y=y;
            return 0;
        }
        if (slot!=8) return not_implemented;
        const auto out=c.arg(3);
        if (!out) return invalid;
        c.memory.write<Va>(out,0);
        const auto flags=Word(c.arg(2));
        auto view=std::make_shared<Object>(vm,Kind::Lock);
        if (!flags || flags>3 || !pixels.region(c.memory,c.arg(1),view->area)) return invalid;
        if (pixels.writer || ((flags&2) && pixels.readers)) return already_locked;
        view->pixels=object.pixels;
        view->flags=flags;
        if (const auto hr=publish(c.memory,view,out)) return hr;
        if (flags&2) pixels.writer=true;
        else ++pixels.readers;
        return 0;
    }

    Word window(Call& c,const Object& object,unsigned slot) {
        auto& m=c.memory;
        const auto& pixels=*object.pixels;
        if (slot==3) {
            m.write(c.arg(1),object.area.width);
            m.write(c.arg(2),object.area.height);
        } else if (slot==4) m.write(c.arg(1),pixels.stride);
        else if (slot==5) {
            const auto row=object.area.width*pixels.format.bytes;
            m.write(c.arg(1),Word(required(pixels.stride,object.area.height,row)));
            m.write(c.arg(2),pixels.start(object.area));
        } else if (slot==6) m.write(c.arg(1),pixels.format.id);
        else return not_implemented;
        return 0;
    }

    Va call(std::string_view name,Call& c) {
        name.remove_prefix(prefix.size());
        unsigned slot{};
        const auto parsed=std::from_chars(name.data(),name.data()+name.size(),slot);
        if (parsed.ec!=std::errc{} || parsed.ptr!=name.data()+name.size()) return invalid;
        std::unique_lock lock(mutex);
        const auto it=objects.find(c.arg(0));
        if (it==objects.end()) return invalid;
        const auto object=it->second;
        auto& m=c.memory;
        if (slot>=slots[unsigned(object->kind)]) return invalid;
        if (!slot) {
            if (!c.arg(2)) return bad_pointer;
            m.write<Va>(c.arg(2),0);
            const auto iid=m.read<Guid>(c.arg(1));
            if (iid!=unknown && iid!=interfaces[unsigned(object->kind)] &&
                !(iid==source_id && object->source())) return no_interface;
            m.write(c.arg(2),object->self);
            ++object->refs;
            return 0;
        }
        if (slot==1) return ++object->refs;
        if (slot==2) {
            if (!--object->refs) {
                if (object->kind==Kind::Lock) {
                    if (object->flags&2) object->pixels->writer=false;
                    else --object->pixels->readers;
                }
                objects.erase(it);
                if (object->encoding) {
                    --object->encoding->owners;
                    object->encoding->cleanup(c,lock);
                }
            }
            return object->refs;
        }
        if (object->kind==Kind::Factory) return factory(c,slot,lock);
        if (object->kind==Kind::Decoder) return decoder(c,*object,slot);
        if (object->encoding) return encode(c,*object,slot,lock);
        if (object->kind==Kind::Lock) return window(c,*object,slot);
        if (slot>=8) {
            if (object->kind==Kind::Converter) return converter(c,*object,slot);
            if (object->kind==Kind::Bitmap) return bitmap(c,*object,slot);
            return not_implemented;
        }
        if (!object->pixels) return not_initialized;
        const auto& pixels=*object->pixels;
        const auto& output=object->output ? *object->output : pixels.format;
        switch (slot) {
        case 3: m.write(c.arg(1),pixels.width); m.write(c.arg(2),pixels.height); return 0;
        case 4: m.write(c.arg(1),output.id); return 0;
        case 5: m.write(c.arg(1),pixels.dpi_x); m.write(c.arg(2),pixels.dpi_y); return 0;
        case 6: return no_palette;
        case 7: return copy_pixels(c,pixels,output);
        default: return not_implemented;
        }
    }
};

void Com::bind_wic(const RegisterService& service) {
    wic_=std::make_shared<Wic>(*this);
    for (unsigned i=0;i<wic_->tokens.size();++i)
        wic_->tokens[i]=service(std::string(prefix)+std::to_string(i));
    add_class(imaging_class,[state=wic_](Call& c,const Guid& iid,Va out) { return state->create(c,iid,out); });
}

Va Com::wic_call(std::string_view name,Call& c) {
    if (!wic_) return no_component;
    try { return wic_->call(name,c); }
    catch (const MemoryFault&) { return bad_pointer; }
    catch (const FileError& e) { return 0x80070000u|(e.code&0xffff); }
    catch (const std::bad_alloc&) { return no_memory; }
}

} // namespace transmute::win64
