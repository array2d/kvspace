#undef NDEBUG
#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <type_traits>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>
#include <sqlite3.h>
#ifdef BYTE_INDEXES
#include <art.h>
#include <libcuckoo/cuckoohash_map.hh>
#include <kvspace/kvspace.h>
#endif

using Member = std::variant<std::string, uint64_t>;

using Coordinate = std::array<int32_t, 2>;

struct CoordinateHash {
    size_t operator()(const Coordinate& coordinate) const {
        uint64_t word;
        std::memcpy(&word, coordinate.data(), sizeof word);
        return std::hash<uint64_t>{}(word);
    }
};

template<class Lookup>
static void measure(const std::vector<unsigned>& order, unsigned count, Lookup lookup) {
    for (unsigned index = 0; index < count; ++index)
        assert(lookup(index) == index);
    uint64_t errors = 0;
    auto start = std::chrono::steady_clock::now();
    for (unsigned index : order)
        errors |= lookup(index) ^ index;
    auto elapsed = std::chrono::steady_clock::now() - start;
    assert(!errors);
    std::printf("lookup,%zu,%lld\n", order.size(),
                static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()));
}

static void bind_member(sqlite3_stmt *statement, const Member& member) {
    if (auto text = std::get_if<std::string>(&member))
        assert(sqlite3_bind_text(statement, 1, text->data(), text->size(), SQLITE_STATIC) == SQLITE_OK);
    else
        assert(sqlite3_bind_int64(statement, 1, std::get<uint64_t>(member)) == SQLITE_OK);
}

static void bind_member(sqlite3_stmt *statement, const Coordinate& coordinate) {
    assert(sqlite3_bind_int(statement, 1, coordinate[0]) == SQLITE_OK);
    assert(sqlite3_bind_int(statement, 2, coordinate[1]) == SQLITE_OK);
}

template<class Key>
static void sqlite_lookup(const std::vector<Key>& keys, const std::vector<unsigned>& order) {
    constexpr bool pairs = std::is_same_v<Key, Coordinate>;
    sqlite3 *database;
    sqlite3_stmt *statement;
    assert(sqlite3_open(":memory:", &database) == SQLITE_OK);
    auto execute = [&](const char *command) {
        assert(sqlite3_exec(database, command, nullptr, nullptr, nullptr) == SQLITE_OK);
    };
    if constexpr (pairs) {
        execute("CREATE TABLE members(x INTEGER,y INTEGER,value INTEGER,PRIMARY KEY(x,y)) STRICT, WITHOUT ROWID");
    } else {
        execute("CREATE TABLE members(name ANY PRIMARY KEY, value INTEGER) STRICT, WITHOUT ROWID");
        execute("INSERT INTO members VALUES('3',0),(3,1),(1,2)");
        assert(sqlite3_prepare_v2(database, "SELECT (SELECT value FROM members WHERE name=3.0),"
                                 "(SELECT value FROM members WHERE name=TRUE)", -1, &statement, nullptr) == SQLITE_OK);
        assert(sqlite3_step(statement) == SQLITE_ROW);
        assert(sqlite3_column_int(statement, 0) == 1 && sqlite3_column_int(statement, 1) == 2);
        assert(sqlite3_finalize(statement) == SQLITE_OK);
        execute("DELETE FROM members");
    }
    execute("BEGIN");
    assert(sqlite3_prepare_v2(database, pairs ? "INSERT INTO members VALUES(?,?,?)" : "INSERT INTO members VALUES(?,?)", -1, &statement, nullptr) == SQLITE_OK);
    for (unsigned index = 0; index < keys.size(); ++index) {
        bind_member(statement, keys[index]);
        assert(sqlite3_bind_int64(statement, pairs ? 3 : 2, index) == SQLITE_OK);
        assert(sqlite3_step(statement) == SQLITE_DONE);
        assert(sqlite3_reset(statement) == SQLITE_OK);
    }
    assert(sqlite3_finalize(statement) == SQLITE_OK);
    execute("COMMIT");
    assert(sqlite3_prepare_v2(database, pairs ? "SELECT value FROM members WHERE x=? AND y=?"
                                               : "SELECT value FROM members WHERE name=?", -1, &statement, nullptr) == SQLITE_OK);
    measure(order, keys.size(), [&](unsigned index) {
        bind_member(statement, keys[index]);
        assert(sqlite3_step(statement) == SQLITE_ROW);
        auto result = sqlite3_column_int64(statement, 0);
        assert(sqlite3_reset(statement) == SQLITE_OK);
        return result;
    });
    assert(sqlite3_finalize(statement) == SQLITE_OK);
    assert(sqlite3_close(database) == SQLITE_OK);
}

#ifdef BYTE_INDEXES
static kvspace_segment_t descriptor(const Coordinate& member) {
    return {member.data(), 8, kvspaceArrayType(KVSPACE_INT32, 2), 0};
}

static kvspace_segment_t descriptor(const Member& member) {
    if (auto text = std::get_if<std::string>(&member))
        return {text->data(), text->size(), KVSPACE_STRING, 0};
    return {&std::get<uint64_t>(member), 8, KVSPACE_UINT64, 0};
}

template<class Key>
static std::string encode(const Key& member) {
    auto segment = descriptor(member);
    uint8_t bytes[16];
    uint64_t length;

    assert(!kvspaceKeyEncode(&segment, 1, nullptr, KVSPACE_KEY_SEGMENTS, bytes, sizeof bytes, &length));
    return {reinterpret_cast<char *>(bytes), length};
}
#endif

template<class Key, class Hash = std::hash<Key>>
static void compare(const std::string& name, const std::vector<Key>& keys, const std::vector<unsigned>& order) {
    const unsigned count = keys.size();
    if (name == "SQLite") {
        sqlite_lookup(keys, order);
    } else if (name == "variant" || name == "pair") {
        std::unordered_map<Key, uint64_t, Hash> members;
        members.reserve(count);
        for (unsigned index = 0; index < count; ++index)
            assert(members.emplace(keys[index], index).second);
        measure(order, count, [&](unsigned index) { return members.at(keys[index]); });
#ifdef BYTE_INDEXES
    } else if (name == "libart" || name == "libcuckoo") {
        std::vector<std::string> binary;
        for (auto& member : keys)
            binary.push_back(encode(member));
        if (name == "libart") {
            art_tree tree;
            assert(!art_tree_init(&tree));
            for (unsigned index = 0; index < count; ++index) {
                auto& key = binary[index];
                assert(!art_insert(&tree, reinterpret_cast<const unsigned char *>(key.data()), key.size(),
                                   reinterpret_cast<void *>(uintptr_t(index) + 1)));
            }
            measure(order, count, [&](unsigned index) {
                auto& key = binary[index];
                return reinterpret_cast<uintptr_t>(art_search(&tree,
                    reinterpret_cast<const unsigned char *>(key.data()), key.size())) - 1;
            });
            assert(!art_tree_destroy(&tree));
        } else {
            libcuckoo::cuckoohash_map<std::string, uint64_t> members(count * 2);
            for (unsigned index = 0; index < count; ++index)
                assert(members.insert(binary[index], index));
            measure(order, count, [&](unsigned index) { return members.find(binary[index]); });
        }
#endif
    } else {
        std::abort();
    }
}

int main(int argument_count, char **arguments) {
    assert(argument_count == 5);
    const std::string name = arguments[1];
    unsigned count = std::stoul(arguments[2]);
    std::vector<unsigned> order(std::stoul(arguments[3]));
    assert(std::fread(order.data(), sizeof(unsigned), order.size(), stdin) == order.size());
    assert(order.size() >= count && order.size() % count == 0);
    std::vector<unsigned> sorted(order.begin(), order.begin() + count);
    std::sort(sorted.begin(), sorted.end());
    for (unsigned index = 0; index < count; ++index)
        assert(sorted[index] == index);
    assert(std::equal(order.begin() + count, order.end(), order.begin()));
    if (std::string(arguments[4]) == "grid") {
        constexpr int32_t columns[] = {0, -1, -2, 1};
        std::vector<Coordinate> coordinates;
        for (unsigned index = 0; index < count; ++index)
            coordinates.push_back({static_cast<int32_t>(index / 4 + 1), columns[index % 4]});
        compare<Coordinate, CoordinateHash>(name, coordinates, order);
        return 0;
    }
    assert(std::string(arguments[4]) == "mixed");
    std::vector<Member> keys;
    for (unsigned index = 0; index < count; ++index) {
        uint64_t number = 1000000000 + index / 2;
        keys.push_back(index % 2 ? Member(number) : Member(std::to_string(number)));
    }
    compare(name, keys, order);
}
