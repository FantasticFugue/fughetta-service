#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#endif

import std;
import boost.ut;
import enrollment;
import records;
import content;
import durability;
import support;

namespace {
using namespace boost::ut;
auto status(auto action) -> int {
    try {
        action();
    } catch (const enrollment::refused& error) {
        return error.status;
    }
    return 0;
}
constexpr auto cases = [] {
    "registration persists hashed credentials and stable identities"_test = [] {
        test::scratch scratch{"worker-enrollment"};
        enrollment::credential first, second;
        {
            enrollment::store store{scratch.dir, "workspace-a"};
            first = store.add("same name", "owner", 101);
            second = store.add("same name", "owner", 103);
            expect(status([&] { store.add("", "owner", 104); }) == 400_i);
            expect(first.worker_id != second.worker_id);
            expect(status([&] { store.authenticate("workspace-b", first.worker_id, first.secret); }) == 401_i);
            expect(status([&] { store.authenticate("workspace-a", first.worker_id, "bad"); }) == 401_i);
            auto authenticated = store.authenticate("workspace-a", first.worker_id, first.secret, 110);
            expect(authenticated.has_value());
            store.rename(first.worker_id, "renamed");
            auto listed = store.list();
            expect(listed.size() == 2_u);
            auto disk = test::slurp(scratch.dir / "worker-registry" / "registry.json");
            expect(disk.find(first.secret) == std::string::npos);
            expect(disk.find(second.secret) == std::string::npos);
            store.revoke(first.worker_id, 120);
            expect(!store.active(first.worker_id));
            expect(store.active(second.worker_id));
        }
        auto backup = scratch.dir / "registry-backup.json";
        durability::durable_private_write(backup, test::slurp(scratch.dir / "worker-registry" / "registry.json"));
        test::scratch recovery{"worker-enrollment-recovery"};
        std::filesystem::create_directories(recovery.dir / "worker-registry");
        durability::durable_private_write(recovery.dir / "worker-registry" / "registry.json", test::slurp(backup));
        {
            enrollment::store restored{recovery.dir, "workspace-a"};
            expect(restored.list().size() == 2_u);
            expect(status([&] { restored.authenticate("workspace-a", first.worker_id, first.secret); }) == 401_i);
            expect(restored.authenticate("workspace-a", second.worker_id, second.secret).has_value());
        }
        expect(throws<std::runtime_error>([&] { enrollment::store wrong{recovery.dir, "workspace-b"}; }));
    };
    "a device registration retried after restart keeps its Worker identity"_test = [] {
        test::scratch scratch{"paired-worker"};
        const auto binding = std::string(64, 'a');
        const auto machine = std::string(64, 'b');
        std::string id;
        {
            enrollment::store store{scratch.dir, "workspace"};
            id = store.pair(binding, machine, "paired machine", "owner", 101).worker_id;
        }
        enrollment::store reopened{scratch.dir, "workspace"};
        expect(reopened.pair(binding, machine, "paired machine", "owner", 105).worker_id == id);
        expect(reopened.list().size() == 1_u);
        expect(status([&] { reopened.pair(binding, std::string(64, 'c'), "paired machine", "owner"); }) == 409_i);
        auto authenticated = reopened.authenticate("workspace", id, machine, 110);
        expect(authenticated.has_value());
        reopened.revoke(id, 115);
        expect(status([&] { reopened.pair(binding, machine, "paired machine", "owner"); }) == 409_i);
    };
    "execution receipts bind the signing credential to the active Worker"_test = [] {
        test::scratch scratch{"worker-receipt"};
        enrollment::store store{scratch.dir, "workspace"};
        const auto first = store.add("first", "owner");
        const auto second = store.add("second", "owner");
        const content::receipt_key key{first.secret};
        semantic::execution_receipt receipt{first.workspace_id, first.worker_id, "snapshot", "recipe", "semantic_shard", "shard", "execution", {}};
        receipt.signature = key.sign(receipt.payload());
        expect(store.verify(first.worker_id, receipt) == std::optional{key.public_key()});
        expect(!store.verify(second.worker_id, receipt));
        auto altered = receipt;
        altered.subject_id = "different-shard";
        expect(!store.verify(first.worker_id, altered));
        store.revoke(first.worker_id);
        expect(!store.verify(first.worker_id, receipt));
        expect(content::receipt_key::verify(key.public_key(), receipt.payload(), receipt.signature));
    };
    "concurrent registrations create distinct identities"_test = [] {
        test::scratch scratch{"worker-enrollment-race"};
        enrollment::store store{scratch.dir, "workspace-a"};
        std::vector<std::jthread> attempts;
        for (int i = 0; i < 8; ++i)
            attempts.emplace_back([&] { store.add("machine", "owner", 501); });
        attempts.clear();
        expect(store.list().size() == 8_u);
    };
    "credential files reject exposed permissions and symbolic links"_test = [] {
        test::scratch scratch{"worker-private-file"};
        auto path = scratch.dir / "credential.json";
        durability::durable_private_write(path, "secret");
        auto receive = [](const std::filesystem::path& file, std::string& read) {
            try {
                for (auto bytes : durability::read_private(file, 64))
                    read.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            } catch (const durability::unreadable&) {
                return false;
            }
            return true;
        };
        std::string read;
        expect(receive(path, read));
        expect(read == "secret");
#if defined(_WIN32)
        PSECURITY_DESCRIPTOR exposed = nullptr;
        expect(fatal(::ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;OW)(A;;GR;;;WD)", SDDL_REVISION_1, &exposed, nullptr) != FALSE));
        const auto descriptor = std::unique_ptr<void, decltype(&::LocalFree)>{exposed, &::LocalFree};
        expect(fatal(::SetFileSecurityW(path.c_str(), DACL_SECURITY_INFORMATION, descriptor.get()) != FALSE));
#else
        std::filesystem::permissions(path, std::filesystem::perms::group_read, std::filesystem::perm_options::add);
#endif
        expect(!receive(path, read));
        durability::durable_private_write(path, "new secret");
        expect(receive(path, read));
#if !defined(_WIN32)
        auto link = scratch.dir / "link";
        std::filesystem::create_symlink(path, link);
        expect(!receive(link, read));
#endif
    };
};
} // namespace
int main(int argc, const char** argv) {
    boost::ut::suite<"enrollment">{cases};
    return boost::ut::cfg<>.run({.argc = argc, .argv = argv}) ? 1 : 0;
}
