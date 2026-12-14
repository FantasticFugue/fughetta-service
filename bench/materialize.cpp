import std;
import spdlog;
import async;
import difference;
import durability;
import workspace;

namespace {
namespace fs = std::filesystem;
using clock_type = std::chrono::steady_clock;
constexpr std::size_t mib = 1u << 20, width = 128;

struct measurements {
    std::vector<double> milliseconds;
    template <class callable_type> auto time(callable_type&& op) -> double {
        const auto begin = clock_type::now();
        op();
        const double ms = std::chrono::duration<double, std::milli>(clock_type::now() - begin).count();
        milliseconds.push_back(ms);
        return ms;
    }
    void print(std::string_view stage) {
        std::ranges::sort(milliseconds);
        const auto n = milliseconds.size();
        console::print(std::format("{} n={} median_ms={:.4f} max_ms={:.4f}", stage, n, milliseconds[n / 2], milliseconds.back()));
    }
};

void run(const fs::path& parent, std::size_t size, std::size_t count, std::size_t length, std::size_t repeats) {
    if (!size || size % width || !count || !length || !repeats || size / (count + 1) < length + 8 * width)
        throw std::invalid_argument("edits must fit into disjoint hunk windows");
    auto root = parent / std::format("fughetta-materialize-{}", std::random_device{}());
    if (!fs::create_directory(root))
        throw std::runtime_error("expected no scratch directory yet");
    struct cleanup {
        fs::path dir;
        ~cleanup() {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    } temporary{root};
    const auto origin = root / "origin";
    fs::create_directory(origin);
    constexpr auto filename = "source.txt";
    {
        std::ofstream file(origin / filename, std::ios::binary);
        file.exceptions(std::ios::badbit | std::ios::failbit);
        std::string line(width, 'a');
        line.back() = '\n';
        for (std::size_t i = 0; i < size / width; ++i) {
            std::to_chars(line.data(), line.data() + width - 1, i);
            file.write(line.data(), width);
        }
        file.close();
    }

    workspaces::workspace world{origin, root / "state", root / "state"};
    measurements linear_render, patch_render, patch_write, patch_total, flatten, full_write, full_total;
    auto previous = world.parsed(world.snapshot(), filename);
    std::size_t patch_bytes = 0;
    for (std::size_t sample = 0; sample < repeats; ++sample) {
        const auto before = previous->text();
        std::string replacement(length, sample % 2 ? 'c' : 'b');
        std::ranges::fill(replacement | std::views::drop(width - 1) | std::views::stride(width), '\n');
        std::vector<difference::replacement> edits;
        for (auto i = count; i > 0; --i) {
            const auto pos = (size / (count + 1) * i) / width * width;
            edits.push_back({pos, pos + length, replacement});
        }
        auto current = world.hold().write(filename, edits);
        auto diff = [&] {
            std::string patch;
            std::string reference;
            auto indexed = [&] { return patch_render.time([&] { patch = previous->diff(edits, filename); }); };
            auto linear = [&] { linear_render.time([&] { reference = difference::unified(before, edits, filename, filename); }); };
            double ms;
            if (sample % 2) {
                linear();
                ms = indexed();
            } else {
                ms = indexed();
                linear();
            }
            if (patch != reference)
                throw std::runtime_error("expected the indexed diff to match the full scan");
            if (patch.empty())
                throw std::runtime_error("expected a patch");
            patch_bytes = patch.size();
            ms += patch_write.time([&] { durability::durable_write(root / "change.patch", patch); });
            patch_total.milliseconds.push_back(ms);
        };
        auto full = [&] {
            std::string_view bytes;
            auto ms = flatten.time([&] { bytes = current->text(); });
            if (bytes.size() != size)
                throw std::runtime_error("expected the snapshot to keep its length");
            ms += full_write.time([&] { durability::durable_write(root / filename, bytes); });
            full_total.milliseconds.push_back(ms);
        };
        if (sample % 2) {
            full();
            diff();
        } else {
            diff();
            full();
        }
        std::ifstream file(root / filename, std::ios::binary);
        file.exceptions(std::ios::failbit | std::ios::badbit);
        std::string actual(length, '\0');
        for (const auto& edit : edits) {
            file.seekg(edit.start);
            file.read(actual.data(), actual.size());
            if (actual != replacement)
                throw std::runtime_error("expected materialized content to match");
        }
        previous = std::move(current);
    }
    console::print(std::format("size_bytes={} regions={} bytes_per_region={} last_patch_bytes={} full_bytes={}", size, count, length, patch_bytes, size));
    linear_render.print("diff_render_full_scan");
    patch_render.print("diff_render_indexed");
    patch_write.print("diff_durable_write");
    patch_total.print("diff_total");
    flatten.print("full_flatten");
    full_write.print("full_durable_write");
    full_total.print("full_total");
}

}

auto main(int argc, char** argv) -> int {
    if (argc != 6) {
        console::complain("usage: materialize-bench SCRATCH_DIRECTORY FILE_MiB REGIONS BYTES_PER_REGION SAMPLES");
        return 2;
    }
    try {
        auto number = [](std::string_view arg) {
            std::size_t n{};
            const auto [end, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), n);
            if (ec != std::errc{} || end != arg.data() + arg.size() || !n || n > std::numeric_limits<std::size_t>::max() / mib)
                throw std::invalid_argument("expected a positive size");
            return n;
        };
        run(argv[1], number(argv[2]) * mib, number(argv[3]), number(argv[4]), number(argv[5]));
    } catch (const std::exception& e) {
        console::complain(e.what());
        return 1;
    }
}
