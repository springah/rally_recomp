// Are the game's files whole? See rl_game_files.h.
//
// This program runs one default.xex only (kGameSha1), and the package that one comes
// from has one set of data files: the table. A file somebody changed on purpose
// mostly has another size than the original. That is what tells damage from a change:
//   missing                                   damaged
//   the right size, another content           damaged
//   shorter, but it begins as the original    cut short: damaged
//   any other size                            not known: one line in the log, and the game starts
// It can be wrong about a changed file that came out at the original's size, or shorter with the same beginning.
// So the message names the way through, RL_ANY_GAME_FILES=1.
// Nothing is refused for a file that the game may never ask for (kMaybe).
// Before a start default.xex itself has to be that one too (QuickLook). Look does not ask for it: the set-up window
// and --prepare compare it themselves, with words of their own.
//
// The files are 1.3 GB, too much to read at every start. What was read and found whole is remembered with its size and
// date, and read again only when one of the two has changed. A file that a start had no time to finish is remembered with
// how far it came. --prepare and the set-up window read everything.
#include "rl_game_files.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/process_exit.h>
#include <rex/system.h>

#include "launcher/game_source.h"

namespace rex {
void ShowOrLogMessageBox(SimpleMessageBoxType type, std::string_view message);   // main.cpp
}

namespace rl_game_files {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

struct Known {
    const char* name;
    uint32_t size;
    uint64_t head;   // checksum of the first 64 bytes
    uint64_t all;
};

constexpr Known kFiles[] = {
#include "rl_game_file_table.inc"
};

// Under Resources: the files that the game did not open in runs through its start, the demos, the menus and three
// races, and that have no opened counterpart for another car, stage or language either. Nothing says when it asks for
// them; many are the makers' own tools. "*" stands for any letters.
constexpr std::string_view kMaybe[] = {
    "attract/attract_main_data.s", "Audio/Reverb.bin", "bootup/ratings_us_rally bootup_data.s", "bootup/video/*",
    "DATA/Rally/ghost360_icon.PNG", "DATA/Rally/replayicon.PNG", "frontend/*editor_xml_file.s",
    "frontend/credits.txt", "frontend/demo/*", "frontend/editors_xml_file.s", "frontend/envslides resources_data.s",
    "frontend/frontendediting_*", "frontend/loading/loading_stadium4_data.s", "frontend/menu_inrace_graph_xml_file.s",
    "frontend/menu_inrace_handling_xml_file.s", "frontend/menu_inrace_trackdeform_xml_file.s",
    "frontend/revo pack1 resources2_data.s", "frontend/sr_arcade_upsell_xml_file.s",
    "frontend/sr_audiooptions_xml_file.s", "frontend/sr_carcollection_xml_file.s",
    "frontend/sr_chooseplayercontroller_xml_file.s", "frontend/sr_displaymenu_xml_file.s",
    "frontend/sr_handlingmenu_xml_file.s", "frontend/sr_languagemenu_xml_file.s", "frontend/sr_qa_xml_file.s",
    "frontend/sr_qr_tran_xml_file.s", "frontend/sr_quickrace_countryselect_xml_file.s",
    "frontend/sr_quickrace_hub_xml_file.s", "frontend/sr_quickswitches_xml_file.s",
    "frontend/sr_selectdevice_xml_file.vbf", "frontend/sr_timeattack_ghostdetails_xml_file.s",
    "frontend/sr_viewreplaysmenu_xml_file.s", "frontend/upsell_*",
    "frontend/Xenon/sr_xenon_control_mswheeadvl_xml_file.s", "frontend/Xenon/sr_xenon_controlleroptions_xml_file.s",
    "global_data.s", "granny/arc*", "granny/box_data.s", "granny/buffalowalkanim*", "granny/driverall_data.s",
    "granny/ele_ubershader*", "granny/goat_test2*", "granny/lodtest_data.s", "granny/ricktator_data.s",
    "granny/spectator*", "granny/temperatespectator*", "granny/tropicalspectator*", "Main_Release/cars/*_model.s",
    "Main_Release/cars/cubemap_data.s", "Main_Release/tracks/Stadium4/*", "Movies/loading640x320.usm",
    "Movies/MOVIE_EVO_X.usm", "Movies/SegaRally_Citroen.usm", "noncarmodels/oildrummodel_data.s", "Particles/Fog/*",
    "Particles/Helicopter/*", "Particles/Kickup/*", "Particles/Trackside/*", "sr_singleplayermenu_xml_file.s",
    "sra_fe_messageosd_data.s", "SurfacePairEffects/surfacepair_data.s", "system/carlivery_data.s",
    "system/cars_data.s", "system/shadows_cast_data.s", "system/tracks_data.s", "system/world_environment_data.s",
};

bool Maybe(std::string_view name) {
    name.remove_prefix(std::string_view("Resources/").size());
    return std::any_of(std::begin(kMaybe), std::end(kMaybe), [name](std::string_view known) {
        const size_t star = known.find('*');
        if (star == known.npos) return name == known;
        const std::string_view front = known.substr(0, star), back = known.substr(star + 1);
        return name.size() >= front.size() + back.size() && name.starts_with(front) && name.ends_with(back);
    });
}

constexpr size_t kHead = 64;
constexpr size_t kChunk = 1u << 20;   // (a multiple of 8: see Checksum)

// The one of scripts/gen_game_file_table.py: fast, not for security. It begins with the file's size as `h`, and a
// file may be given in pieces when all but the last are a multiple of 8 bytes.
uint64_t Checksum(uint64_t h, const char* data, size_t size) {
    for (size_t i = 0; i < size; i += 8) {
        uint64_t word = 0;
        std::memcpy(&word, data + i, size - i < 8 ? size - i : 8);
        h = (h ^ word) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
    }
    return h;
}

std::string Lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    return text;
}

struct Found {
    fs::path path;
    int64_t size = -1;   // -1: cannot be told
    int64_t date = 0;
};

// The files under Resources by their names in lower case (the game does not mind the case).
// False when the folder cannot be read to its end: then nothing is known, and `unread` is the subfolder it stopped at.
bool List(const fs::path& root, std::map<std::string, Found>& files, fs::path& unread) {
    std::error_code ec;
    fs::path at = root / "Resources";   // the entry looked at last: a folder that cannot be opened is found out behind it
    fs::recursive_directory_iterator it(at, fs::directory_options::follow_directory_symlink, ec);
    if (ec == std::errc::no_such_file_or_directory) return true;
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        at = it->path();
        std::error_code e2;
        if (it->is_directory(e2)) continue;
        Found found{it->path()};
        const uintmax_t size = it->file_size(e2);
        if (!e2) found.size = int64_t(size);
        found.date = int64_t(it->last_write_time(e2).time_since_epoch().count());
        std::string name = Lower(rex::path_to_utf8(it->path().lexically_relative(root)));
        std::replace(name.begin(), name.end(), '\\', '/');
        files.emplace(std::move(name), std::move(found));
    }
    if (!ec) return true;
    REXLOG_WARN("game files: not looked at, the folder cannot be listed ({})", ec.message());
    std::error_code e2;
    if (fs::is_regular_file(at, e2)) at = at.parent_path();
    unread = at.lexically_relative(root);
    return false;
}

// The files that were read and found whole, as they were then: "size|date" by name. "size|date|bytes|checksum" for one
// that is read only so far, "size|date|damaged" for one that is damaged.
using Seen = std::map<std::string, std::string>;

// (Another number when the table changes, or how a file is looked at.)
constexpr char kSeenHeader[] = "rally game files 1";

std::string Mark(const Found& found) { return std::to_string(found.size) + "|" + std::to_string(found.date); }

std::string DamagedMark(const Found& found) { return Mark(found) + "|damaged"; }

// Two lines, the second one the folder, then one for each file. Of another folder, or not to be read: empty.
Seen ReadSeen(const fs::path& file, const fs::path& root) {
    Seen seen;
    std::ifstream in(file, std::ios::binary);
    std::string line;
    if (!std::getline(in, line) || line != kSeenHeader) return seen;
    if (!std::getline(in, line) || line != rex::path_to_utf8(root)) return seen;
    while (std::getline(in, line)) {
        const size_t name = line.rfind('|');
        if (name != std::string::npos) seen[line.substr(name + 1)] = line.substr(0, name);
    }
    return seen;
}

// When it cannot be written the files are read again at the next start, no more.
void WriteSeen(const fs::path& file, const fs::path& root, const Seen& seen) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << kSeenHeader << "\n" << rex::path_to_utf8(root) << "\n";
    for (const auto& [name, mark] : seen) out << mark << "|" << name << "\n";
}

// One file of the table that has to be read.
struct Job {
    size_t index;   // in kFiles
    const Found* found;
    uint64_t at = 0;               // read already, by an earlier start too; a multiple of kChunk
    uint64_t h = 0;                // the checksum of that
    bool damaged = false;          // an earlier start found it damaged: read first
    bool stops = false;            // damage in it stops this start: then it is judged whole, however long that takes
    bool read = false;             // false: there was no time for it, or not for all of it
    std::optional<uint64_t> sum;   // nothing: it could not be read
};

// "size|date|bytes|checksum": where an earlier start stopped. Anything odd: from the beginning.
void GoOnFrom(Job& job, std::string_view mark) {
    const std::string whole = Mark(*job.found) + "|";
    if (!mark.starts_with(whole)) return;
    mark.remove_prefix(whole.size());
    const char* const end = mark.data() + mark.size();
    uint64_t at = 0, h = 0;
    const auto first = std::from_chars(mark.data(), end, at);
    if (first.ec != std::errc() || first.ptr == end || *first.ptr != '|') return;
    const auto second = std::from_chars(first.ptr + 1, end, h);
    if (second.ec != std::errc() || second.ptr != end) return;
    if (at == 0 || at % kChunk != 0 || at >= kFiles[job.index].size) return;
    job.at = at;
    job.h = h;
}

// The checksum of the file's first bytes, as many as the original has, into job.sum. Not when they cannot be read, when
// `stop` came, or when it is later than `until`: then the job keeps how far it came. `done` counts bytes.
void Sum(Job& job, std::vector<char>& buffer, std::atomic<uint64_t>& done, const std::atomic<bool>& stop,
         std::optional<Clock::time_point> until) {
    const uint64_t size = kFiles[job.index].size;
    job.read = true;
    // (Unbuffered, in large pieces: an ifstream takes twice as long.)
    const std::unique_ptr<FILE, int (*)(FILE*)> in(rex::filesystem::OpenFile(job.found->path, "rb"), &std::fclose);
    if (!in) return;
    std::setvbuf(in.get(), nullptr, _IONBF, 0);
    if (job.at == 0) job.h = size;
    else if (!rex::filesystem::Seek(in.get(), int64_t(job.at), SEEK_SET)) return;
    while (job.at < size) {
        if (until && Clock::now() > *until) {
            job.read = false;
            return;
        }
        const size_t want = size_t(std::min<uint64_t>(buffer.size(), size - job.at));
        if (stop || std::fread(buffer.data(), 1, want, in.get()) != want) return;
        job.h = Checksum(job.h, buffer.data(), want);
        job.at += want;
        done += want;
    }
    job.sum = job.h;
}

// On four threads: a virus scanner can take longer with each file than the reading does. After `until` no file is begun,
// and one that is being read stops where it is, but for those that were damaged before and stop this start: they come
// first in `jobs`, and the start has to say so again. `progress` is called on this thread, and may throw to end it all.
void ReadAll(std::vector<Job>& jobs, std::optional<Clock::time_point> until, const std::function<void(double)>& progress) {
    if (jobs.empty()) return;
    uint64_t total = 1;
    for (const Job& job : jobs) total += kFiles[job.index].size;
    std::atomic<uint64_t> done{0};
    std::atomic<size_t> next{0};
    std::atomic<int> working{4};
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int i = working; i > 0; --i) {
        threads.emplace_back([&] {
            std::vector<char> buffer(kChunk);
            for (size_t j; (j = next++) < jobs.size() && !stop;) {
                const bool at_once = jobs[j].damaged && jobs[j].stops;
                if (until && !at_once && Clock::now() > *until) break;
                const bool went_on = jobs[j].at != 0;
                Sum(jobs[j], buffer, done, stop, at_once ? std::nullopt : until);
                // Bad, but the first part is only remembered: judged by the whole file, however long that takes when it
                // stops the start.
                if (went_on && jobs[j].sum && *jobs[j].sum != kFiles[jobs[j].index].all) {
                    jobs[j].at = 0;
                    jobs[j].sum.reset();
                    Sum(jobs[j], buffer, done, stop, jobs[j].stops ? std::nullopt : until);
                }
            }
            --working;
        });
    }
    const auto join = [&threads] {
        for (std::thread& thread : threads) thread.join();
    };
    try {
        while (progress && working > 0) {
            progress(double(done) / double(total));
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    } catch (...) {
        stop = true;
        join();
        throw;
    }
    join();
}

// It has another size than the original: does it begin as that one does? Nothing when it cannot be read.
std::optional<bool> BeginsAlike(const Known& known, const Found& found) {
    if (found.size < 0) return std::nullopt;
    std::vector<char> head(size_t(std::min<uint64_t>(uint64_t(found.size), kHead)));
    std::ifstream in(found.path, std::ios::binary);
    if (!in.read(head.data(), std::streamsize(head.size()))) return std::nullopt;
    return head.size() < kHead || Checksum(kHead, head.data(), kHead) == known.head;
}

// The game's program file itself, before a start. One that is not there or cannot be read is no damage: the start goes on
// and says what it makes of it.
std::optional<Damage> LookAtProgram(const fs::path& root) {
    std::error_code ec;
    if (!fs::is_regular_file(root / "default.xex", ec)) return std::nullopt;
    const std::string sha1 = rally::launcher::Sha1OfFile(root / "default.xex");
    if (sha1 == kGameSha1) return std::nullopt;
    if (sha1.empty()) {
        REXLOG_WARN("game files: default.xex not looked at, it cannot be read");
        return std::nullopt;
    }
    REXLOG_ERROR("game files: default.xex is damaged or is not the game this program runs (its SHA-1 is {}, not {})", sha1,
                 kGameSha1);
    if (AnyAllowed()) {
        REXLOG_WARN("game files: let through all the same, by RL_ANY_GAME_FILES=1 (default.xex)");
        return std::nullopt;
    }
    return Damage{"default.xex", "is damaged or is not the game this program runs", 1};
}

// `seen` may be null: everything is read. `unread`: as for Look, may be null.
std::optional<Damage> LookAt(const fs::path& root, Seen* seen, std::optional<Clock::time_point> until,
                             const std::function<void(double)>& progress, fs::path* unread) {
    fs::path nobody_asked;
    if (unread == nullptr) unread = &nobody_asked;
    std::error_code ec;
    if (!fs::is_regular_file(root / "default.xex", ec)) return std::nullopt;
    const auto begun = Clock::now();
    std::map<std::string, Found> files;
    // (A name that is not valid UTF-16, which Windows allows, makes path_to_utf8 throw.)
    try {
        if (!List(root, files, *unread)) return std::nullopt;
    } catch (const std::exception& error) {
        REXLOG_WARN("game files: not looked at to the end ({})", error.what());
        return std::nullopt;
    }
    constexpr size_t kCount = std::size(kFiles);
    std::vector<const Found*> found(kCount, nullptr);
    std::vector<const char*> wrong(kCount, nullptr);   // what is wrong with it for sure
    std::vector<bool> strange(kCount, false);
    std::vector<bool> closed(kCount, false);           // strange because it cannot be read
    std::vector<Job> jobs;
    const bool any = AnyAllowed();
    for (size_t i = 0; i < kCount; ++i) {
        const Known& known = kFiles[i];
        const auto it = files.find(Lower(known.name));
        if (it == files.end()) {
            wrong[i] = "is missing";
            continue;
        }
        found[i] = &it->second;
        // The folder's listing can be behind (a file with a second name, a hard link): the file itself is asked before
        // it is called anything but whole.
        if (it->second.size != int64_t(known.size)) {
            std::error_code e2;
            const uintmax_t itself = fs::file_size(it->second.path, e2);
            if (!e2) it->second.size = int64_t(itself);
        }
        const int64_t size = found[i]->size;
        if (size == int64_t(known.size)) {
            const auto before = seen != nullptr ? seen->find(known.name) : Seen::iterator();
            if (seen == nullptr || before == seen->end() || before->second != Mark(*found[i])) {
                jobs.push_back({i, found[i]});
                jobs.back().stops = !any && !Maybe(known.name);
                if (seen != nullptr && before != seen->end()) {
                    GoOnFrom(jobs.back(), before->second);
                    jobs.back().damaged = before->second == DamagedMark(*found[i]);
                }
            }
        } else if (size == 0) {
            wrong[i] = "is empty";
        } else {
            const std::optional<bool> alike = BeginsAlike(known, *found[i]);
            if (alike.value_or(false) && size < int64_t(known.size)) {
                wrong[i] = "is cut short";
            } else {
                strange[i] = true;
                closed[i] = !alike;
            }
        }
    }
    std::stable_partition(jobs.begin(), jobs.end(), [](const Job& job) { return job.damaged; });
    ReadAll(jobs, until, progress);
    size_t read = 0;
    for (const Job& job : jobs) {
        const Known& known = kFiles[job.index];
        read += job.read ? 1 : 0;
        const bool whole = job.sum && *job.sum == known.all;
        if (job.read && !job.sum) strange[job.index] = closed[job.index] = true;
        if (job.sum && !whole) wrong[job.index] = "is damaged";
        if (seen == nullptr) continue;
        if (whole) (*seen)[known.name] = Mark(*job.found);
        else if (!job.read && job.at != 0 && !job.damaged)
            (*seen)[known.name] = Mark(*job.found) + "|" + std::to_string(job.at) + "|" + std::to_string(job.h);
        // So the next start says the same, and does not let the game start because its time was over. (Not for a file
        // that is only logged.)
        else if ((job.sum || job.damaged) && !Maybe(known.name))
            (*seen)[known.name] = DamagedMark(*job.found);
        else seen->erase(known.name);
    }
    Damage damage;
    for (size_t i = 0; i < kCount; ++i) {
        const Known& known = kFiles[i];
        if (strange[i]) {
            REXLOG_WARN("game files: {} is not the original ({} bytes, not {}) or cannot be read; if the game stops or "
                        "crashes, unpack the game again", known.name, found[i]->size, known.size);
        }
        if (closed[i] && unread->empty()) *unread = known.name;
        if (wrong[i] == nullptr) continue;
        if (Maybe(known.name)) {
            REXLOG_WARN("game files: {} {}; the game may not need it", known.name, wrong[i]);
            continue;
        }
        REXLOG_ERROR("game files: {} {}", known.name, wrong[i]);
        if (damage.count++ == 0) {
            damage.file = known.name;
            damage.wrong = wrong[i];
        }
    }
    const auto took = Clock::now() - begun;
    REXLOG_WARN("game files: looked at in {} ms ({} of {} read{})",
                std::chrono::duration_cast<std::chrono::milliseconds>(took).count(), read, kCount,
                read == jobs.size() ? "" : ", " + std::to_string(jobs.size() - read) + " left for the next start");
    if (damage.count == 0) return std::nullopt;
    if (AnyAllowed()) {
        REXLOG_WARN("game files: let through all the same, by RL_ANY_GAME_FILES=1 ({} not as the original)", damage.count);
        return std::nullopt;
    }
    return damage;
}

}  // namespace

bool AnyAllowed() {
    const char* const any = std::getenv("RL_ANY_GAME_FILES");
    return any != nullptr && *any == '1';
}

std::optional<Damage> Look(const fs::path& root, const std::function<void(double)>& progress, fs::path* unread) {
    return LookAt(root, nullptr, std::nullopt, progress, unread);
}

std::optional<Damage> QuickLook(const fs::path& root, const fs::path& seen_file) {
    // The window stands still meanwhile. The first start reads for about a second; where it takes much longer (a hard
    // disk) the next starts go on with it.
    const auto until = Clock::now() + std::chrono::seconds(3);
    // The program file first: the data files are known for that one only.
    std::optional<Damage> damage = LookAtProgram(root);
    if (!damage) {
        Seen seen = ReadSeen(seen_file, root);
        const Seen before = seen;
        damage = LookAt(root, &seen, until, {}, nullptr);
        if (seen != before) WriteSeen(seen_file, root, seen);
    }
    return damage;
}

void EndIfDamaged(const fs::path& root, const fs::path& seen_file) {
    const std::optional<Damage> damage = QuickLook(root, seen_file);
    if (!damage) return;
    const bool program = damage->file == "default.xex";
    std::string text = std::string("SEGA Rally Online Arcade did not start: ") +
                       (program ? "the game's program file " : "a file of the game ") + damage->wrong + ".\n\n" +
                       damage->file + "\nin " + rex::path_to_utf8(root) + "\n";
    if (damage->count > 1) text += "(and " + std::to_string(damage->count - 1) + " more: the log names them)\n";
    text += "\nUnpack the game again: rename the file default.xex in that folder and start the game. Its set-up window "
            "then opens and takes your game package. The files that were there are kept (in a folder named game.before, if "
            "they were replaced). Your settings and saves stay.";
    // Another default.xex may also come out of the player's own package: then unpacking it again is no help.
    if (program) {
        text += "\n\nIf the set-up window then says that your game files are another version, this program is not made for "
                "them. To start all the same, give default.xex its name back first.";
    }
    text += "\n\nIf you changed this file yourself, or want to start all the same: start the game with "
            "RL_ANY_GAME_FILES=1 in the environment, at every start.";
    REXLOG_WARN("game files: the game does not start. Unpack it again, or start it with RL_ANY_GAME_FILES=1 in the "
                "environment, if you changed the file yourself");
    rex::ShowOrLogMessageBox(rex::SimpleMessageBoxType::Error, text);
    rex::FlushAndEndProcess(kDamaged);
}

}  // namespace rl_game_files
