export module workspace:document;
import std;
import kernel;
import dependencies;
import difference;
import content;
import cas;
import syntax;
import durability;
import openssl;
import :records;

export namespace workspaces {
class slice_set {
public:
    using underlying_type = std::vector<syntax::source_slice>;
    slice_set() = default;
    slice_set(underlying_type value) : value_(std::make_shared<const underlying_type>(std::move(value))) {}
    explicit slice_set(std::shared_ptr<const underlying_type> value) : value_(std::move(value)) {}
    auto get() const -> const underlying_type& { return *value_; }
    operator const underlying_type&() const { return get(); }
    auto begin() const -> underlying_type::const_iterator { return get().begin(); }
    auto end() const -> underlying_type::const_iterator { return get().end(); }
    auto at(std::size_t index) const -> const syntax::source_slice& { return get().at(index); }
    auto find(std::string_view id) const -> std::optional<std::reference_wrapper<const syntax::source_slice>> {
        std::call_once(names_->once, [&] {
            names_->by_name.reserve(get().size());
            for (const auto& member : get())
                names_->by_name.emplace(member.id, std::cref(member));
        });
        auto found = names_->by_name.find(id);
        if (found == names_->by_name.end())
            return std::nullopt;
        return found->second;
    }
    auto owner(std::size_t begin, std::size_t end) const -> std::optional<std::reference_wrapper<const syntax::source_slice>> {
        std::optional<std::reference_wrapper<const syntax::source_slice>> found;
        for (const auto& item : get())
            if ((!found || entity::within(item.id, found->get().id)) && std::ranges::any_of(item.origin, [&](auto span) {
                    return span.first <= begin && end <= span.second && (begin < end || (span.first < begin && begin < span.second));
                }))
                found = std::cref(item);
        return found;
    }
    friend auto operator==(const slice_set& a, const underlying_type& b) -> bool { return a.get() == b; }

private:
    struct index {
        std::once_flag once;
        std::unordered_map<std::string_view, std::reference_wrapper<const syntax::source_slice>> by_name;
    };
    std::shared_ptr<index> names_ = std::make_shared<index>();
    std::shared_ptr<const underlying_type> value_ = std::make_shared<const underlying_type>();
};

class document {
    using buffer = std::shared_ptr<const crdt::text_buffer<run_id>>;
    mutable buffer runs_;
    engine::derived<crdt::visible_text> pieces_{"edit.pieces"};

public:
    engine::projections facts;
    auto pieces() const -> const crdt::visible_text& {
        return *pieces_.demand([&] {
            std::shared_ptr<const crdt::visible_text> result = runs_->visible();
            runs_.reset();
            return result;
        });
    }
    document(std::string_view path, buffer runs) : runs_(std::move(runs)), path_(path) {}
    auto text() const -> std::string_view { return pieces().text(); }
    auto bytes() const -> cas::blob { return pieces().bytes(); }
    auto digest() const -> const content::hash& {
        std::call_once(hashed_, [&] {
            if (digest_.empty())
                digest_ = content::hash_of(pieces().text());
        });
        return digest_;
    }
    auto diff(std::span<const syntax::replacement> edits, std::string_view path) const -> std::string {
        return engine::evaluate("edit.diff", path, [&] { return difference::unified(pieces(), edits, path, path); });
    }
    document(document&&) = delete;
    document(const document&) = delete;
    template <class bytes_type> document(std::string_view path, bytes_type bytes, content::hash digest = {}) : path_(path), digest_(std::move(digest)) {
        pieces_.publish(std::make_shared<const crdt::visible_text>(std::make_shared<crdt::run_text>(std::move(bytes))));
    }
    static auto share(std::string_view path, cas::blob bytes, content::hash digest) -> std::shared_ptr<const document> {
        struct slot {
            std::once_flag once;
            std::shared_ptr<const document> value;
        };
        static std::mutex mutex;
        static std::map<std::pair<content::hash, fs::path>, std::weak_ptr<slot>> known;
        static std::size_t sweep = 64;
        std::shared_ptr<slot> shared;
        {
            std::lock_guard held(mutex);
            if (known.size() >= sweep) {
                std::erase_if(known, [](const auto& item) { return item.second.expired(); });
                sweep = std::max<std::size_t>(64, known.size() * 2);
            }
            auto& current = known[{digest, fs::path{path}.extension()}];
            shared = current.lock();
            if (!shared)
                current = shared = std::make_shared<slot>();
        }
        std::call_once(shared->once, [&] { shared->value = std::make_shared<const document>(path, std::move(bytes), std::move(digest)); });
        return {shared, shared->value.get()};
    }
    document(const document& old, std::unique_ptr<const crdt::visible_text> pieces, std::span<const syntax::replacement> edits) : path_(old.path_) {
        pieces_.publish(std::move(pieces));
        syntax_.demand([&] { return update(old, edits); });
    }
    document(std::shared_ptr<const document> old, buffer runs, std::shared_ptr<const operations> ops, std::span<const syntax::replacement> edits)
        : runs_(std::move(runs)), parent_(std::move(old)), operations_(std::move(ops)), path_(parent_->path_) {
        for (const auto& [edit, op] : std::views::zip(edits, *operations_))
            changes_.push_back({edit.start, edit.end, op.text});
    }

private:
    mutable std::shared_ptr<const document> parent_;
    mutable std::shared_ptr<const operations> operations_;
    mutable std::vector<syntax::replacement> changes_;
    auto update(const document& old, std::span<const syntax::replacement> edits) const -> std::shared_ptr<const syntax::parsed_file> {
        std::lock_guard held(old.mutex_);
        std::optional<syntax::affected_scope> scope;
        const auto prior = old.slices_.get();
        auto parsed = std::make_shared<const syntax::parsed_file>(
            old.tree().changed(pieces(), edits, prior ? std::optional<std::reference_wrapper<std::optional<syntax::affected_scope>>>{scope} : std::nullopt));
        if (scope) {
            if (auto inherited = old.modules_.get())
                modules_.publish(std::move(inherited));
            reuse_ = reuse{prior, std::move(*scope)};
        }
        return parsed;
    }

public:
    auto scope(std::size_t begin, std::size_t end) const -> syntax::byte_range {
        std::lock_guard held(mutex_);
        return *facts.derive<syntax::byte_range>("edit.scope", std::format("{}:{}", begin, end),
                                                 [&] { return std::make_shared<const syntax::byte_range>(tree().enclosing_scope(begin, end)); });
    }
    auto placed(std::size_t begin, std::size_t end) const -> std::string {
        const auto bytes = text();
        while (begin < end && std::string_view{" \t\r\n"}.contains(bytes[begin]))
            ++begin;
        while (begin < end && std::string_view{" \t\r\n"}.contains(bytes[end - 1]))
            --end;
        const auto found = slices().owner(begin, end);
        return std::string{found ? std::string_view{found->get().id} : entity::root};
    }
    auto fragments(std::string_view name) const -> std::vector<syntax::byte_range> {
        if (const auto found = slices().find(name))
            return found->get().origin;
        if (name == entity::root)
            return {{0, text().size()}};
        return {};
    }
    auto clean() const -> bool {
        std::lock_guard held(mutex_);
        return *facts.derive<bool>("edit.clean", {}, [&] { return std::make_shared<const bool>(tree().clean()); });
    }
    auto outline() const -> syntax::outline {
        std::lock_guard held(mutex_);
        return *facts.derive<syntax::outline>("edit.outline", {}, [&] { return std::make_shared<const syntax::outline>(tree().analyze(true)); });
    }
    auto errors() const -> std::vector<std::uint64_t> {
        std::lock_guard held(mutex_);
        return *lines_.demand([&] { return std::make_shared<const std::vector<std::uint64_t>>(tree().error_lines()); });
    }
    auto error_ranges() const -> std::vector<syntax::byte_range> {
        std::lock_guard held(mutex_);
        return *ranges_.demand([&] { return std::make_shared<const std::vector<syntax::byte_range>>(tree().error_ranges()); });
    }
    auto errors_within(std::size_t begin, std::size_t end) const -> std::size_t {
        std::lock_guard held(mutex_);
        return *facts.derive<std::size_t>("edit.error_count", std::format("{}:{}", begin, end),
                                          [&] { return std::make_shared<const std::size_t>(tree().errors_within(begin, end)); });
    }
    auto modules() const -> syntax::module_links {
        std::lock_guard held(mutex_);
        const auto& parsed = tree();
        return *modules_.demand([&] { return std::make_shared<const syntax::module_links>(parsed.modules()); });
    }
    auto locations() const -> content::hash {
        std::lock_guard held(mutex_);
        return *locations_.demand([&] { return std::make_shared<const content::hash>(tree().locations()); });
    }
    auto slices() const -> slice_set {
        std::lock_guard held(mutex_);
        return slice_set{slices_.demand([&] {
            const auto& parsed = tree();
            auto value = std::make_shared<const std::vector<syntax::source_slice>>(reuse_ ? parsed.slices(*reuse_->previous, reuse_->scope) : parsed.slices());
            reuse_.reset();
            return value;
        })};
    }

private:
    auto tree() const -> const syntax::parsed_file& {
        return *syntax_.demand([&] {
            if (!parent_)
                return std::make_shared<const syntax::parsed_file>(path_, pieces().text());
            auto value = update(*parent_, changes_);
            operations_.reset();
            parent_.reset();
            changes_ = {};
            return value;
        });
    }
    using symbols = std::shared_ptr<const std::vector<syntax::source_slice>>;
    struct reuse {
        symbols previous;
        syntax::affected_scope scope;
    };
    std::string path_;
    mutable std::mutex mutex_;
    mutable std::once_flag hashed_;
    mutable content::hash digest_;
    engine::derived<syntax::parsed_file> syntax_{"edit.tree"};
    engine::derived<syntax::module_links> modules_{"edit.module_links"};
    engine::derived<slice_set::underlying_type> slices_{"edit.declarations"};
    engine::derived<content::hash> locations_{"edit.positions"};
    engine::derived<std::vector<std::uint64_t>> lines_{"edit.lines"};
    engine::derived<std::vector<syntax::byte_range>> ranges_{"edit.ranges"};
    mutable std::optional<reuse> reuse_;
};

struct source_facts {
    engine::projections parsed;
};
struct hosted_file {
    content::hash digest{};
    cas::blob bytes{};
    std::shared_ptr<source_facts> facts{};
    auto visible(std::string_view path) const -> std::shared_ptr<const document> {
        return facts->parsed.derive<document>("edit.document", fs::path{path}.extension().generic_string(),
                                              [&] { return document::share(path, bytes, digest); });
    }
};
class source_store {
    using file_stamp = durability::file_stamp;
    struct file_read {
        std::once_flag once;
        hosted_file file;
        std::exception_ptr failed;
        bool materialize{};
    };
    struct stamped_file {
        file_stamp stamp{};
        content::hash digest{};
        std::weak_ptr<const std::string> bytes{};
        std::weak_ptr<file_read> reading{};
        std::shared_ptr<source_facts> facts = std::make_shared<source_facts>();
    };
    struct stamp_cache {
        cas::hot_cache<std::string> contents;
        std::mutex mutex;
        std::map<std::filesystem::path, stamped_file> stamps;
    };
    static auto stamps(const std::filesystem::path& path) -> stamp_cache& {
        static std::array<stamp_cache, 16> caches;
        return caches[std::filesystem::hash_value(path) % caches.size()];
    }
    static auto read_file(const std::filesystem::path& path, file_stamp expected, bool materialize, content::hash digest) -> hosted_file {
        std::ifstream input{path, std::ios::binary};
        const auto unreadable = [&] {
            throw std::filesystem::filesystem_error("expected a readable host file", path, std::make_error_code(std::errc::io_error));
        };
        if (!input)
            unreadable();
        hosted_file file{std::move(digest)};
        std::uintmax_t consumed = 0;
        if (materialize) {
            if (!std::in_range<std::size_t>(expected.size) || !std::in_range<std::streamsize>(expected.size))
                throw std::length_error("expected a host file within string capacity");
            auto bytes = std::make_shared<std::string>();
            bytes->resize_and_overwrite(static_cast<std::size_t>(expected.size), [&](char* buffer, std::size_t size) {
                input.read(buffer, static_cast<std::streamsize>(size));
                return static_cast<std::size_t>(input.gcount());
            });
            consumed = bytes->size();
            if (consumed == expected.size && input.peek() != std::char_traits<char>::eof())
                unreadable();
            if (file.digest.empty())
                file.digest = content::hash_of(*bytes);
            file.bytes = std::move(bytes);
        } else {
            std::array<char, 64u << 10> buffer;
            openssl::sha256 hash;
            while (input.read(buffer.data(), buffer.size()) || input.gcount()) {
                const auto count = static_cast<std::size_t>(input.gcount());
                consumed += count;
                hash.update(std::string_view{buffer.data(), count});
            }
            file.digest = content::to_hex(hash.finish());
        }
        if (input.bad() || !input.eof() || consumed != expected.size || durability::inspect(path) != expected)
            unreadable();
        return file;
    }

public:
    template <bool materialize>
    static auto stamped(const std::filesystem::path& backing, std::optional<file_stamp> observed = {}, bool cache_cold = false) -> hosted_file {
        auto& cache = stamps(backing);
        const auto current = observed ? *observed : durability::inspect(backing);
        if (!current.regular)
            throw std::runtime_error("expected a regular source file: " + backing.string());
        for (;;) {
            std::shared_ptr<file_read> reading;
            content::hash known;
            std::shared_ptr<source_facts> facts;
            {
                std::lock_guard held(cache.mutex);
                if (cache.stamps.size() >= 16384 && !cache.stamps.contains(backing)) {
                    auto victim = cache.stamps.begin();
                    while (victim != cache.stamps.end() && !victim->second.reading.expired())
                        ++victim;
                    if (victim != cache.stamps.end())
                        cache.stamps.erase(victim);
                }
                auto& file = cache.stamps[backing];
                if (file.stamp != current)
                    file = {.stamp = current};
                facts = file.facts;
                if (!file.digest.empty()) {
                    if constexpr (!materialize)
                        return {.digest = file.digest};
                    else {
                        auto bytes = cache.contents.find(file.digest.str());
                        if (!bytes)
                            bytes = file.bytes.lock();
                        if (bytes)
                            return {.digest = file.digest, .bytes = std::move(bytes), .facts = facts};
                    }
                }
                reading = file.reading.lock();
                if (!reading) {
                    reading = std::make_shared<file_read>();
                    reading->materialize = materialize || (cache_cold && current.size <= (4u << 20));
                    file.reading = reading;
                }
                known = file.digest;
            }
            std::call_once(reading->once, [&] {
                try {
                    reading->file = engine::evaluate("edit.external", backing.generic_string(),
                                                     [&] { return read_file(backing, current, reading->materialize, std::move(known)); });
                    reading->file.facts = facts;
                    std::lock_guard held(cache.mutex);
                    const auto slot = cache.stamps.find(backing);
                    if (slot == cache.stamps.end() || slot->second.reading.lock() != reading)
                        return;
                    auto& file = slot->second;
                    file.digest = reading->file.digest;
                    if (auto& bytes = reading->file.bytes) {
                        if (auto shared = cache.contents.find(file.digest.str()))
                            bytes = std::move(shared);
                        else
                            cache.contents.put(file.digest.str(), bytes, sizeof(std::string) + bytes->size(), 4u << 20);
                        file.bytes = bytes;
                    }
                    file.reading.reset();
                } catch (...) {
                    reading->failed = std::current_exception();
                }
            });
            if (reading->failed)
                std::rethrow_exception(reading->failed);
            if constexpr (materialize) {
                if (reading->file.bytes)
                    return reading->file;
            } else
                return {.digest = reading->file.digest};
        }
    }
};
struct incomplete_write {
    std::int64_t revision{}, cause{};
    std::vector<syntax::byte_range> errors{};
    friend auto operator==(const incomplete_write&, const incomplete_write&) -> bool = default;
};
struct checked_document {
    std::shared_ptr<const document> visible;
    std::vector<syntax::byte_range> errors{};
};
struct projection {
    std::shared_ptr<const workspaces::document> document;
    std::vector<incomplete_write> filtered{};
};
}
