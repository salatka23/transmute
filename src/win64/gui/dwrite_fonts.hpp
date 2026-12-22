#pragma once

// DirectWrite's font objects: files and their loaders, faces, collections,
// families, sets and references. A program's own fonts work completely.
// The files of host fonts stay on the host: their font files are opaque
// tokens that can be handed back to DirectWrite but never read.

#include "win64/gui/dwrite_design.hpp"
#include "win64/gui/dwrite_ids.hpp"

namespace transmute::win64::dwrite {

class Factory;
class FontFace;
class FontFamily;
class FontCollection;
class FontSet;

enum : Word { model_typographic = 0, model_wws = 1, private_use = 2 /* the collection of end-user characters */ };

// ------------------------------------------------------------------- files

struct Contents {
    std::shared_ptr<const offscreen::fonts::File> file; // null for a host font
    std::vector<FacePtr> faces;                         // by index, null when unusable
    Word file_type{}, face_type{6};
};

class FontFile final : public Object {
public:
    std::string id;                 // files with the same id are the same font
    Com loader;
    std::vector<Byte> key;
    std::unique_ptr<Block> key_memory;
    std::shared_ptr<const Contents> held;

    FontFile(Host& h, std::string id, Com loader, std::vector<Byte> key);
    const Contents& contents(Call& c);     // throws the loader's error
    const Contents& usable(Call& c);       // also throws when it holds no font
    Va method(Call& c, unsigned facet, unsigned slot) override;
};
Ptr<FontFile> file_reference(Host& h, Call& c, Va loader, std::vector<Byte> key);
Ptr<FontFile> path_reference(Host& h, Call& c, const std::u16string& path, std::optional<std::uint64_t> time);
// The file object of a face that did not come from one.
Ptr<FontFile> face_file(Host& h, Call& c, const FacePtr& face);

// One face as every object refers to it.
struct Instance {
    FacePtr face;                   // null until its file is read
    Ptr<FontFile> file;             // null for a face GDI or the host supplied
    unsigned index{}, simulations{};
    std::vector<Axis> axes;

    std::string id() const;         // of the file and index
    bool same(const Instance& o) const {
        return index == o.index && simulations == o.simulations && axes == o.axes && id() == o.id();
    }
    void load(Call& c);
    DesignPtr design() const { return dwrite::design(face, axes); }
};

// ------------------------------------------------------------------- faces

class FontFace final : public Object {
public:
    Ptr<Factory> visible;           // while the guest holds the face
    Pin<Factory> factory;
    Instance instance;
    DesignPtr design;
    std::string key;
    std::map<Word, Va> tables;      // copies the guest reads

    FontFace(Host& h, Factory& f, Instance i, std::string key);
    ~FontFace() override;
    Va method(Call& c, unsigned facet, unsigned slot) override;
    void shown(bool on) override;
    unsigned simulations() const { return instance.simulations; }
    double scaled(Short glyph, double em) const { return design->advance(glyph) * em / design->units; }
    double gdi_advance(Short glyph, double em, double pixels_per_dip) const; // whole pixels, in DIPs
private:
    Va reference_method(Call& c, unsigned slot);
};
Metrics gdi_metrics(const Design& d, double pixels);
Word rendering_mode(const Design& d, double pixels, Word measuring, double threshold);
Word grid_fit(const Design& d, double pixels, Word measuring, double threshold);

class FaceReference final : public Object {
public:
    Ptr<Factory> factory;
    Instance instance;
    FaceReference(Host& h, Factory& f, Instance i);
    Va method(Call& c, unsigned facet, unsigned slot) override;
};
Va reference_method(Call& c, Factory& factory, Instance& instance, unsigned slot);

class LocalizedStrings final : public Object {
public:
    Strings strings;
    LocalizedStrings(Host& h, Strings s);
    Va method(Call& c, unsigned facet, unsigned slot) override;
};
Word give_strings(Host& h, Call& c, unsigned out, Strings strings);

// ------------------------------------------------------------- collections

struct Family {
    std::u16string name;
    Strings names;                  // filled when loaded
    std::vector<Instance> fonts;
    bool loaded{};
};
struct Families {
    std::vector<Family> list;
    Word model{model_wws};
    bool system{};
    std::uint64_t generation{};

    const Family& load(std::size_t index);
    std::optional<std::size_t> find(std::u16string_view name) const;
};
struct SetItem;
std::shared_ptr<Families> group(std::vector<SetItem> fonts, Word model);
std::shared_ptr<Families> system_families(Word model);

struct Wanted { unsigned weight{400}, stretch{5}, style{}; };
int distance(const Design& d, unsigned simulations, const Wanted& w);
// Positions of a family's fonts, nearest first.
std::vector<unsigned> matching(const Family& family, const Wanted& w);

class FontCollection final : public Object {
public:
    Ptr<Factory> visible;           // of the system collection
    Pin<Factory> factory;
    std::shared_ptr<Families> families;
    Va event{};
    FontCollection(Host& h, Factory& f, std::shared_ptr<Families> families, bool counted);
    ~FontCollection() override;
    Va method(Call& c, unsigned facet, unsigned slot) override;
};

class FontFamily final : public Object {
public:
    Ptr<FontCollection> collection;
    std::size_t index;
    FontFamily(Host& h, FontCollection& c, std::size_t index);
    const Family& family() const { return collection->families->load(index); }
    Va method(Call& c, unsigned facet, unsigned slot) override;
};

class FontList final : public Object {
public:
    Ptr<FontFamily> family;
    std::vector<unsigned> fonts;
    FontList(Host& h, FontFamily& f, std::vector<unsigned> fonts);
    Va method(Call& c, unsigned facet, unsigned slot) override;
};

class Font final : public Object {
public:
    Ptr<FontFamily> family;
    Instance instance;
    DesignPtr design;
    Font(Host& h, FontFamily& f, Instance i);
    Va method(Call& c, unsigned facet, unsigned slot) override;
    unsigned weight() const;
    unsigned style() const;
};
unsigned shown_weight(const Design& d, unsigned simulations);
unsigned shown_style(const Design& d, unsigned simulations);
// The font of `collection` that is this face, or null.
Ptr<Font> font_of(Host& h, FontCollection& collection, const Instance& instance);

struct SetItem {
    Instance instance;
    struct Property { Word id; std::u16string value, locale; };
    std::vector<Property> given;
    Strings property(Word id) const; // locale, value
};
class FontSet final : public Object {
public:
    Ptr<Factory> visible;
    Pin<Factory> factory;
    std::vector<SetItem> items;
    FontSet(Host& h, Factory& f, std::vector<SetItem> items, bool counted);
    ~FontSet() override;
    Va method(Call& c, unsigned facet, unsigned slot) override;
};
std::vector<Instance> instances(const FontSet& set);

// ----------------------------------------------------------------- factory

class Factory final : public Object {
public:
    bool shared;
    std::vector<Com> file_loaders, collection_loaders;
    std::map<std::string, FontFace*> faces;
    std::map<Word, FontCollection*> collections;   // the live system collections by model
    std::map<Word, std::shared_ptr<Families>> system;
    FontSet* set{};
    Object* interop{};
    Object* queue{};
    Object* fallback{};

    Factory(Host& h, bool shared);
    ~Factory() override;
    Va method(Call& c, unsigned facet, unsigned slot) override;
    Ptr<FontFace> face(Call& c, Instance instance);
    Ptr<FontCollection> system_collection(Word model, bool check);
    bool registered(Va loader) const;
};

struct Store {
    struct Host_ { FacePtr face; Word id; };
    std::map<std::string, std::weak_ptr<const Contents>> contents;
    std::map<const void*, Word> ids;
    std::map<Word, FacePtr> faces;
    std::map<std::string, Object*> streams;
    Pin<Object> local, resources; // the loaders of files and of faces GDI loaded
    Pin<Factory> shared;

    Word id(const FacePtr& face);
};
Object& local_loader(Host& h);

Ptr<FontSet> system_set(Host& h, Factory& f);
Ptr<FontCollection> set_collection(Host& h, Call& c, Factory& f, const FontSet& set, Word model);
Ptr<Object> make_memory_loader(Host& h);
Ptr<Object> make_set_builder(Host& h, Factory& f);
Ptr<Object> make_resource(Host& h, Factory& f, Instance i);
Ptr<FontCollection> custom_collection(Host& h, Call& c, Factory& f, Va loader, Va key, Word size);
std::vector<Axis> read_axes(Call& c, Va address, Word count);

} // namespace transmute::win64::dwrite
