import boost.ut;
import std;
import content;
import codec;
import bearer;
import version;
import json;
import sodium;
import gateway;

#include "gateway_fixture.hpp"

auto main() -> int {
    using namespace boost::ut;

    "unified SHA-256 across content, codec, and bearer"_test = [] {
        const std::string_view payload = "fughetta-service-sha256-check";
        const auto h1 = content::hash_of(payload).str();
        const auto h2 = nodes::digest_of(payload);
        const auto h3 = bearer::hash(payload);
        expect(h1.size() == 64u);
        expect(h1 == h2);
        expect(h1 == h3);
        expect(content::is_hash(h1));
    };

    "a typed reference takes its identity from the representative its type provides"_test = [] {
        struct unordered {
            std::vector<std::int32_t> items;
            auto representative() const -> std::string {
                auto sorted = items;
                std::ranges::sort(sorted);
                return json::write(sorted);
            }
        };
        struct listed {
            std::vector<std::int32_t> items;
        };
        expect(content::refer(std::string{"bytes"}).blob() == content::hash_of("bytes"));
        expect(content::refer(unordered{{3, 1, 2}}) == content::refer(unordered{{1, 2, 3}}));
        expect(content::refer(listed{{3, 1, 2}}) != content::refer(listed{{1, 2, 3}}));
        static_assert(!std::equality_comparable_with<content::ref<unordered>, content::ref<listed>>);
        static_assert(!std::convertible_to<content::ref<unordered>, content::ref<listed>>);
        static_assert(!std::convertible_to<content::hash, content::ref<listed>>);
    };

    "bearer token minting and header parsing"_test = [] {
        const auto tok = bearer::mint();
        expect(tok.size() == 64u);
        const auto header = "Bearer " + tok;
        const auto extracted = bearer::read(header);
        expect(extracted.has_value());
        expect(*extracted == tok);
        expect(!bearer::read("Basic abc").has_value());
    };

    "semver parsing and constraints"_test = [] {
        const auto v = provisioning::parse_version("23.1.4");
        expect(v.has_value());
        expect(v->release[0] == 23u);
        expect(v->release[1] == 1u);
        expect(v->release[2] == 4u);
    };

    "gateway tokens are checked against the published keys"_test = [] {
        const fixture::signer key{"k1", 7}, other{"k2", 9};
        const std::string issuer = "https://gateway.example.com", workspace = "ws-1";
        const auto now = fixture::now_seconds();
        gateway::verifier keys;
        expect(!keys.loaded());
        expect(keys.verify(key.sign(fixture::claims_for(workspace, issuer, now)), issuer, workspace, true, now).error() == gateway::refusal::unknown_key);
        keys.replace(gateway::parse_keys(key.published()));
        expect(keys.loaded());

        auto accepted = keys.verify(key.sign(fixture::claims_for(workspace, issuer, now)), issuer, workspace, false, now);
        expect(accepted.has_value() && accepted->sub == "user-1" && accepted->caller == "Claude Code" && accepted->email == "a@example.com");
        expect(keys.verify(key.sign(fixture::claims_for(workspace, issuer, now)), issuer, workspace, false, now).error() == gateway::refusal::replayed);
        expect(keys.verify(key.sign(fixture::claims_for(workspace, issuer, now)), issuer, workspace, true, now).has_value());

        expect(keys.verify(key.sign(fixture::claims_for("ws-2", issuer, now, "j2")), issuer, workspace, false, now).error() ==
               gateway::refusal::wrong_audience);
        expect(keys.verify(key.sign(fixture::claims_for(workspace, "https://evil.example.com", now, "j3")), issuer, workspace, false, now).error() ==
               gateway::refusal::wrong_issuer);
        expect(keys.verify(key.sign(fixture::claims_for(workspace, issuer, now - 200, "j4")), issuer, workspace, false, now).error() ==
               gateway::refusal::expired);
        auto long_lived = fixture::claims_for(workspace, issuer, now, "j5");
        long_lived.exp = now + gateway::longest_lifetime + 1;
        expect(keys.verify(key.sign(long_lived), issuer, workspace, false, now).error() == gateway::refusal::expired);
        expect(keys.verify(other.sign(fixture::claims_for(workspace, issuer, now, "j6")), issuer, workspace, false, now).error() ==
               gateway::refusal::unknown_key);

        fixture::signer impostor{"k1", 9};
        expect(keys.verify(impostor.sign(fixture::claims_for(workspace, issuer, now, "j7")), issuer, workspace, false, now).error() ==
               gateway::refusal::bad_signature);
        auto token = key.sign(fixture::claims_for(workspace, issuer, now, "j8"));
        auto forged = key.sign(fixture::claims_for(workspace, issuer, now, "j9"));
        const auto dot = [](const std::string& t) { return std::pair{t.find('.'), t.rfind('.')}; };
        auto spliced =
            token.substr(0, dot(token).first) + forged.substr(dot(forged).first, dot(forged).second - dot(forged).first) + token.substr(dot(token).second);
        expect(keys.verify(spliced, issuer, workspace, false, now).error() == gateway::refusal::bad_signature);
        expect(keys.verify("not-a-token", issuer, workspace, false, now).error() == gateway::refusal::malformed);

        expect(!keys.take_refresh());
        keys.request_refresh();
        expect(keys.take_refresh() && !keys.take_refresh());
        expect(throws([] { gateway::parse_keys(R"({"keys":[]})"); }));
    };

    return 0;
}
