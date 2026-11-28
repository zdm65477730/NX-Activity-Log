#include "Application.ExportJob.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <locale>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>
#include "utils/Time.hpp"
#include "utils/Utils.hpp"

namespace {
    constexpr const char * EXPORT_DIR = "/switch/NX-Activity-Log";
    constexpr const char * EXPORT_TMP_PATH = "/switch/NX-Activity-Log/export.json.tmp";
    constexpr const char * EXPORT_PATH = "/switch/NX-Activity-Log/export.json";
    constexpr std::size_t IO_BUFFER_SIZE = 32 * 1024;

    inline bool isUtf8Continuation(unsigned char byte) {
        return (byte & 0xC0) == 0x80;
    }

    // Stream a JSON-escaped, valid UTF-8 string without DOM allocation or exceptions.
    // Malformed UTF-8 bytes (e.g. non-standard NACP text) are replaced with U+FFFD.
    void writeJsonString(std::ostream & out, const std::string & str) {
        static constexpr char HEX_DIGITS[] = "0123456789abcdef";

        out.put('"');
        std::size_t i = 0;
        while (i < str.size()) {
            const unsigned char b0 = static_cast<unsigned char>(str[i]);
            if (b0 < 0x80) {
                switch (b0) {
                    case '"':
                        out.write("\\\"", 2);
                        break;
                    case '\\':
                        out.write("\\\\", 2);
                        break;
                    case '\b':
                        out.write("\\b", 2);
                        break;
                    case '\f':
                        out.write("\\f", 2);
                        break;
                    case '\n':
                        out.write("\\n", 2);
                        break;
                    case '\r':
                        out.write("\\r", 2);
                        break;
                    case '\t':
                        out.write("\\t", 2);
                        break;
                    default:
                        if (b0 < 0x20) {
                            const char esc[6] = {
                                '\\', 'u', '0', '0',
                                HEX_DIGITS[(b0 >> 4) & 0x0F],
                                HEX_DIGITS[b0 & 0x0F]
                            };
                            out.write(esc, 6);
                        } else {
                            out.put(static_cast<char>(b0));
                        }
                        break;
                }
                ++i;
            } else if (b0 >= 0xC2 && b0 <= 0xDF && i + 1 < str.size()) {
                const unsigned char b1 = static_cast<unsigned char>(str[i + 1]);
                if (isUtf8Continuation(b1)) {
                    out.write(str.data() + i, 2);
                    i += 2;
                } else {
                    out.write("\xEF\xBF\xBD", 3);
                    ++i;
                }
            } else if (b0 >= 0xE0 && b0 <= 0xEF && i + 2 < str.size()) {
                const unsigned char b1 = static_cast<unsigned char>(str[i + 1]);
                const unsigned char b2 = static_cast<unsigned char>(str[i + 2]);
                bool valid = false;
                if (b0 == 0xE0) {
                    valid = (b1 >= 0xA0 && b1 <= 0xBF) && isUtf8Continuation(b2);
                } else if (b0 == 0xED) {
                    valid = (b1 >= 0x80 && b1 <= 0x9F) && isUtf8Continuation(b2);
                } else {
                    valid = isUtf8Continuation(b1) && isUtf8Continuation(b2);
                }
                if (valid) {
                    out.write(str.data() + i, 3);
                    i += 3;
                } else {
                    out.write("\xEF\xBF\xBD", 3);
                    ++i;
                }
            } else if (b0 >= 0xF0 && b0 <= 0xF4 && i + 3 < str.size()) {
                const unsigned char b1 = static_cast<unsigned char>(str[i + 1]);
                const unsigned char b2 = static_cast<unsigned char>(str[i + 2]);
                const unsigned char b3 = static_cast<unsigned char>(str[i + 3]);
                bool valid = false;
                if (b0 == 0xF0) {
                    valid = (b1 >= 0x90 && b1 <= 0xBF) && isUtf8Continuation(b2) && isUtf8Continuation(b3);
                } else if (b0 == 0xF4) {
                    valid = (b1 >= 0x80 && b1 <= 0x8F) && isUtf8Continuation(b2) && isUtf8Continuation(b3);
                } else {
                    valid = isUtf8Continuation(b1) && isUtf8Continuation(b2) && isUtf8Continuation(b3);
                }
                if (valid) {
                    out.write(str.data() + i, 4);
                    i += 4;
                } else {
                    out.write("\xEF\xBF\xBD", 3);
                    ++i;
                }
            } else {
                out.write("\xEF\xBF\xBD", 3);
                ++i;
            }
        }
        out.put('"');
    }

    const char * eventTypeToString(NX::EventType type) {
        switch (type) {
            case NX::EventType::Applet_Launch:
                return "Launched";
            case NX::EventType::Applet_Exit:
                return "Closed";
            case NX::EventType::Applet_InFocus:
                return "Gained Focus";
            case NX::EventType::Applet_OutFocus:
                return "Lost Focus";
            case NX::EventType::Account_Active:
                return "Account Login";
            case NX::EventType::Account_Inactive:
                return "Account Logout";
            default:
                return "Unknown";
        }
    }
}

namespace Main {
    Application::ExportJob::ExportJob(Application * app, std::atomic<double> & percent) : Aether::ThreadPool::Job(), percent(percent) {
        this->app = app;
    }

    void Application::ExportJob::work() {
        // Reset percentage
        this->percent = 0;

        // Ensure export directory exists without throwing (-fno-exceptions)
        std::error_code ec;
        std::filesystem::create_directories(EXPORT_DIR, ec);

        // Buffer must outlive file stream; pubsetbuf must run before open()
        std::vector<char> ioBuf(IO_BUFFER_SIZE);
        std::ofstream file;
        file.rdbuf()->pubsetbuf(ioBuf.data(), static_cast<std::streamsize>(ioBuf.size()));
        file.open(EXPORT_TMP_PATH, std::ios::binary | std::ios::trunc);
        if (!file.is_open()) {
            this->percent = 100;
            return;
        }
        file.imbue(std::locale::classic());

        struct tm now = Utils::Time::getTmForCurrentTime();
        const std::string exportString = Utils::Time::tmToString(now, "%B %d %Y, %T");
        const int64_t exportTimestamp = static_cast<int64_t>(Utils::Time::getTimeT(now));

        file << "{\n";
        file << "    \"exportString\": ";
        writeJsonString(file, exportString);
        file << ",\n";
        file << "    \"exportTimestamp\": " << exportTimestamp << ",\n";
        file << "    \"exportVersion\": ";
        writeJsonString(file, std::string(VER_STRING));
        file << ",\n";
        file << "    \"users\": [";

        const size_t total = this->app->users.size() * this->app->titles.size();
        bool firstUser = true;
        for (size_t i = 0; i < this->app->users.size(); i++) {
            NX::User * user = this->app->users[i];

            file << (firstUser ? "\n" : ",\n");
            firstUser = false;

            const std::string userId = Utils::formatHexString(user->ID().uid[0]) + Utils::formatHexString(user->ID().uid[1]);
            file << "        {\n";
            file << "            \"id\": ";
            writeJsonString(file, userId);
            file << ",\n";
            file << "            \"name\": ";
            writeJsonString(file, user->username());
            file << ",\n";
            file << "            \"titles\": [";

            bool firstTitle = true;
            for (size_t j = 0; j < this->app->titles.size(); j++) {
                NX::Title * title = this->app->titles[j];

                std::unique_ptr<NX::RecentPlayStatistics> stats(
                    this->app->playdata_->getRecentStatisticsForTitleAndUser(
                        title->titleID(),
                        std::numeric_limits<u64>::min(),
                        std::numeric_limits<u64>::max(),
                        user->ID()
                    )
                );
                std::unique_ptr<NX::PlayStatistics> stats2(
                    this->app->playdata_->getStatisticsForUser(title->titleID(), user->ID())
                );

                const bool recentLaunched = (stats && stats->launches != 0);
                const bool allLaunched = (stats2 && stats2->launches != 0);

                if (recentLaunched || allLaunched) {
                    file << (firstTitle ? "\n" : ",\n");
                    firstTitle = false;

                    std::vector<NX::PlayEvent> events = this->app->playdata_->getPlayEvents(
                        std::numeric_limits<u64>::min(),
                        std::numeric_limits<u64>::max(),
                        title->titleID(),
                        user->ID()
                    );

                    file << "                {\n";
                    file << "                    \"events\": [";
                    if (events.empty()) {
                        file << "],\n";
                    } else {
                        file << "\n";
                        for (size_t k = 0; k < events.size(); k++) {
                            if (k > 0) {
                                file << ",\n";
                            }
                            file << "                        {\n";
                            file << "                            \"clockTimestamp\": " << static_cast<uint64_t>(events[k].clockTimestamp) << ",\n";
                            file << "                            \"steadyTimestamp\": " << static_cast<uint64_t>(events[k].steadyTimestamp) << ",\n";
                            file << "                            \"type\": ";
                            writeJsonString(file, eventTypeToString(events[k].eventType));
                            file << "\n";
                            file << "                        }";
                        }
                        file << "\n                    ],\n";
                    }

                    file << "                    \"id\": ";
                    writeJsonString(file, Utils::formatHexString(title->titleID()));
                    file << ",\n";
                    file << "                    \"name\": ";
                    writeJsonString(file, title->name());
                    file << ",\n";

                    const uint64_t firstPlayed = stats2 ? static_cast<uint64_t>(stats2->firstPlayed) : 0;
                    const uint64_t lastPlayed = stats2 ? static_cast<uint64_t>(stats2->lastPlayed) : 0;
                    const uint32_t launches = std::max(stats ? stats->launches : 0U, stats2 ? stats2->launches : 0U);
                    const uint64_t playtime = std::max(
                        stats ? static_cast<uint64_t>(stats->playtime) : uint64_t{0},
                        stats2 ? static_cast<uint64_t>(stats2->playtime) : uint64_t{0}
                    );

                    file << "                    \"summary\": {\n";
                    file << "                        \"firstPlayed\": " << firstPlayed << ",\n";
                    file << "                        \"lastPlayed\": " << lastPlayed << ",\n";
                    file << "                        \"launches\": " << launches << ",\n";
                    file << "                        \"playtime\": " << playtime << "\n";
                    file << "                    }\n";
                    file << "                }";
                }

                // Update percentage
                if (total > 0) {
                    const size_t current = (i * this->app->titles.size()) + j + 1;
                    this->percent = 99.0 * (static_cast<double>(current) / static_cast<double>(total));
                }

                if (!file.good()) {
                    break;
                }
            }

            file << (firstTitle ? "]\n" : "\n            ]\n");
            file << "        }";

            if (!file.good()) {
                break;
            }
        }

        file << (firstUser ? "]\n" : "\n    ]\n");
        file << "}\n";
        file.flush();
        file.close();
        const bool ok = file.good();

        if (ok) {
            std::filesystem::remove(EXPORT_PATH, ec);
            ec.clear();
            std::filesystem::rename(EXPORT_TMP_PATH, EXPORT_PATH, ec);
            if (ec) {
                std::error_code rmEc;
                std::filesystem::remove(EXPORT_TMP_PATH, rmEc);
            }
        } else {
            std::filesystem::remove(EXPORT_TMP_PATH, ec);
        }

        // Pause so those with little data can still see the process completed successfully
        this->percent = 99.9;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        this->percent = 100;
    }
};
