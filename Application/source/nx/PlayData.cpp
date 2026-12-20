#include <algorithm>
#include <filesystem>
#include <fstream>
#include "nlohmann/json.hpp"
#include "nx/PlayData.hpp"
#include "utils/NX.hpp"
#include "utils/Time.hpp"

// Maximum number of entries to process in one iteration
#define MAX_PROCESS_ENTRIES 32768

namespace NX {
    std::vector<PD_Session> PlayData::getPDSessions(TitleID titleID, AccountUid userID, u64 start_ts, u64 end_ts) {
        // Break each "session" apart and keep if matching titleID and userID
        std::vector<PD_Session> sessions;
        size_t a = 0;
        while (a < this->events.size()) {
            if (this->events[a]->eventType == Applet_Launch) {
                // Find end of session (or start of next session if switch crashed before exit)
                size_t s = a;
                // End of this launch: the next Applet_Exit, or the next Applet_Launch
                // (the latter means the previous launch crashed before logging an exit).
                size_t e = a + 1;
                while (e < this->events.size() && this->events[e]->eventType != Applet_Exit && this->events[e]->eventType != Applet_Launch) {
                    e++;
                }
                const bool hasExit = (e < this->events.size() && this->events[e]->eventType == Applet_Exit);
                // Last event belonging to this session (inclusive)
                const size_t last = hasExit ? e : (e == s + 1 ? s : e - 1);
                bool time_c = false;
                bool titleID_c = false;
                if (titleID == 0 || this->events[a]->titleID == titleID) {
                    titleID_c = true;
                }
                bool userID_c = false;
                // True once any account event (for any user) is seen inside the session
                bool accountBound = false;

                for (size_t k = s + 1; k <= last; k++) {
                    PlayEvent * ev = this->events[k];

                    // Check if every event is in the required range
                    if (ev->clockTimestamp >= start_ts && ev->clockTimestamp <= end_ts) {
                        time_c = true;
                    }
                    // Also check if there is an event prior to event and after
                    if (k > s) {
                        if (ev->clockTimestamp > end_ts && this->events[k-1]->clockTimestamp < start_ts) {
                            time_c = true;
                        }
                    }

                    if (ev->eventType == Account_Active || ev->eventType == Account_Inactive) {
                        accountBound = true;
                        if (ev->userID == userID) {
                            userID_c = true;
                        }
                    }
                }

                // A session belongs to the requested user when one of its account
                // events carries that user's ID. Sessions that contain no account
                // event at all (emulators, homebrew forwarders, ports and other
                // titles launched without a user selection) are not attributable to
                // any account, so they are accepted for every user instead of being
                // dropped. Account-bound sessions of other users stay excluded.
                const bool assigned = userID_c || !accountBound;
                if (time_c && titleID_c && assigned) {
                    struct PD_Session st;
                    st.index = s;
                    // With an Exit the session includes it; otherwise (crash before
                    // exit, or end of log) it stops before the next launch.
                    st.num = hasExit ? (e - s + 1) : (e - s);
                    sessions.emplace_back(st);
                }

                if (hasExit) {
                    a = e + 1;
                } else {
                    // Next Applet_Launch (or end of log) is handled by the outer loop
                    a = e;
                }
            } else {
                a++;
            }
        }

        return sessions;
    }

    RecentPlayStatistics * PlayData::countPlaytime(std::vector<PD_Session> sessions, u64 start_ts, u64 end_ts) {
        // Count playtime + launches
        RecentPlayStatistics * stats = new RecentPlayStatistics;
        stats->titleID = 0;
        stats->playtime = 0;
        stats->launches = 0;

        if (sessions.size() == 0) {
            return stats;
        }

        // Iterate over valid sessions to calculate statistics
        for (size_t i = 0; i < sessions.size(); i++) {
            stats->launches++;

            u64 last_ts = 0;
            u64 last_clock = 0;
            bool in_before = false;
            bool done = false;
            for (size_t j = sessions[i].index; j < sessions[i].index + sessions[i].num; j++) {
                if (done) {
                    break;
                }

                switch (this->events[j]->eventType) {
                    case Applet_Launch:
                        // Skip to first in focus event
                        while (j+1 < this->events.size()) {
                            if (this->events[j+1]->eventType != Applet_InFocus) {
                                j++;
                            } else {
                                break;
                            }
                        }
                    case Applet_Exit:
                    case Account_Active:
                    case Account_Inactive:
                        break;

                    case Applet_InFocus:
                        last_ts = this->events[j]->steadyTimestamp;
                        last_clock = this->events[j]->clockTimestamp;
                        in_before = false;
                        if (this->events[j]->clockTimestamp < start_ts) {
                            last_clock = start_ts;
                            in_before = true;
                        } else if (this->events[j]->clockTimestamp >= end_ts) {
                            done = true;
                        }
                        break;

                    case Applet_OutFocus:
                        if (this->events[j]->clockTimestamp >= end_ts) {
                            stats->playtime += (end_ts - last_clock);
                        } else if (this->events[j]->clockTimestamp >= start_ts) {
                            if (in_before) {
                                stats->playtime += (this->events[j]->clockTimestamp - last_clock);
                            } else {
                                stats->playtime += (this->events[j]->steadyTimestamp - last_ts);
                            }
                        }

                        // Move to last out focus (I don't know why the log has multiple)
                        while (j+1 < this->events.size()) {
                            if (this->events[j+1]->eventType == Applet_OutFocus) {
                                j++;
                            } else {
                                break;
                            }
                        }
                        break;
                }
            }
        }

        return stats;
    }

    PlayEventsAndSummaries PlayData::readPlayDataFromPdm() {
        Result rc;
        PlayEventsAndSummaries ret;

        // Position of first event to read
        s32 offset = 0;
        // Total events read in iteration
        s32 playedTotal = 1;

        // Array to store read events
        PdmPlayEvent *pEvents = new PdmPlayEvent[MAX_PROCESS_ENTRIES];

        // Read all events
        while (playedTotal > 0) {
            memset(pEvents, 0, MAX_PROCESS_ENTRIES * sizeof(PdmPlayEvent));
            rc = pdmqryQueryPlayEvent(offset, pEvents, MAX_PROCESS_ENTRIES, &playedTotal);
            if (R_FAILED(rc) || playedTotal == 0) {
                break;
            }

            // Set next read position to next event
            offset += playedTotal;

            // Process read events
            for (s32 i = 0; i < playedTotal; i++) {
                PlayEvent *event;
                TitleID tmpID;

                // Populate PlayEvent based on event type
                switch (pEvents[i].play_event_type) {
                    case PdmPlayEventType_Account:
                        // Ignore this event if type is 2
                        if (pEvents[i].event_data.account.type == 2) {
                            continue;
                        }

                        event = new PlayEvent;
                        event->type = PlayEvent_Account;

                        // UserID words are wrong way around (why Nintendo?)
                        event->userID.uid[0] = pEvents[i].event_data.account.uid[0];
                        event->userID.uid[0] = (event->userID.uid[0] << 32) | pEvents[i].event_data.account.uid[1];
                        event->userID.uid[1] = (event->userID.uid[1] << 32) | pEvents[i].event_data.account.uid[2];
                        event->userID.uid[1] = (event->userID.uid[1] << 32) | pEvents[i].event_data.account.uid[3];

                        // Set account event type
                        switch (pEvents[i].event_data.account.type) {
                            case 0:
                                event->eventType = Account_Active;
                                break;
                            case 1:
                                event->eventType = Account_Inactive;
                                break;
                        }
                        break;
                    case PdmPlayEventType_Applet:
                        // Ignore this event based on log policy
                        if (pEvents[i].event_data.applet.log_policy != PdmPlayLogPolicy_All) {
                            continue;
                        }

                        // Ignore event with titleID 0
                        tmpID = pEvents[i].event_data.applet.program_id[0];
                        tmpID = (tmpID << 32) | pEvents[i].event_data.applet.program_id[1];
                        if (tmpID == 0) {
                            continue;
                        }

                        if (std::find(this->playedIDs.begin(), this->playedIDs.end(), tmpID) == this->playedIDs.end()) {
                            this->playedIDs.push_back(tmpID);
                        }

                        event = new PlayEvent;
                        event->type = PlayEvent_Applet;

                        // Join two halves of title ID
                        event->titleID = tmpID;

                        // Set applet event type
                        switch (pEvents[i].event_data.applet.event_type) {
                            case PdmAppletEventType_Launch:
                                event->eventType = Applet_Launch;
                                break;
                            case PdmAppletEventType_Exit:
                            case PdmAppletEventType_Exit5:
                            case PdmAppletEventType_Exit6:
                                event->eventType = Applet_Exit;
                                break;
                            case PdmAppletEventType_InFocus:
                                event->eventType = Applet_InFocus;
                                break;
                            case PdmAppletEventType_OutOfFocus:
                            case PdmAppletEventType_OutOfFocus4:
                                event->eventType = Applet_OutFocus;
                                break;
                        }
                        break;
                    // Do nothing for other event types
                    default:
                        continue;
                        break;
                }

                // Set timestamps
                event->clockTimestamp = pEvents[i].timestamp_user;
                event->steadyTimestamp = pEvents[i].timestamp_steady;

                // Add PlayEvent to vector
                ret.first.emplace_back(event);
            }
        }

        // Free memory allocated to array
        delete[] pEvents;

        return ret;
    }

    PlayEventsAndSummaries PlayData::readPlayDataFromImport() {
        PlayEventsAndSummaries ret;

        // Abort if no file
        if (!std::filesystem::exists("/switch/NX-Activity-Log/importedData.json")) {
            return ret;
        }

        // Read in file
        std::ifstream file("/switch/NX-Activity-Log/importedData.json");
        nlohmann::json json = nlohmann::json::parse(file);
        if (json["users"] == nullptr || json["importTimestamp"] == nullptr) {
            return ret;
        }

        this->importTimestamp = json["importTimestamp"];

        // Iterate over each user
        for (nlohmann::json user : json["users"]) {
            if (user["titles"] == nullptr) {
                continue;
            }

            // Iterate over each title
            for (nlohmann::json title : user["titles"]) {
                if (title["id"] == 0) {
                    continue;
                }

                bool hasEntry = false;

                // Create events for title
                if (title["events"] != nullptr) {
                    for (nlohmann::json event : title["events"]) {
                        if (event["clockTimestamp"] != nullptr && event["steadyTimestamp"] != nullptr && event["type"] != nullptr) {
                            EventType type = static_cast<EventType>(event["type"]);

                            PlayEvent *evt = new PlayEvent;
                            evt->type = (type == Account_Active || type == Account_Inactive ? PlayEvent_Account : PlayEvent_Applet);
                            evt->userID = {user["id"][0], user["id"][1]};
                            evt->titleID = title["id"];
                            evt->eventType = type;
                            evt->clockTimestamp = event["clockTimestamp"];
                            evt->steadyTimestamp = event["steadyTimestamp"];

                            hasEntry = true;
                            ret.first.emplace_back(evt);
                        }
                    }
                }

                // Create summary for title
                if (title["summary"] != nullptr) {
                    nlohmann::json summary = title["summary"];
                    if (summary["firstPlayed"] != nullptr && summary["lastPlayed"] != nullptr && summary["playtime"] != nullptr && summary["launches"] != nullptr) {
                        PlayStatistics * stats = new PlayStatistics;
                        stats->titleID = title["id"];
                        stats->firstPlayed = summary["firstPlayed"];
                        stats->lastPlayed = summary["lastPlayed"];
                        stats->playtime = summary["playtime"];
                        stats->launches = summary["launches"];

                        hasEntry = true;
                        ret.second.emplace_back(stats);
                    }
                }

                // Store data if entry added
                if (hasEntry) {
                    if (std::find_if(this->importTitles.begin(), this->importTitles.end(), [title](std::pair<u64, std::string> entry) { return (title["id"] == entry.first); }) == this->importTitles.end()) {
                        if (title["id"] != 0) {
                            this->importTitles.emplace_back(std::make_pair(title["id"], title["name"]));
                        }
                    }
                }
            }
        }
        return ret;
    }

    PlayData::PlayData() : currentProgress(0), maxProgress(1), progressCallback(nullptr) {
        // Read in all data simultaneously
        this->pdmThread = std::async(std::launch::async, [this]() -> PlayEventsAndSummaries {
            return this->readPlayDataFromPdm();
        });
        this->impThread = std::async(std::launch::async, [this]() -> PlayEventsAndSummaries {
            return this->readPlayDataFromImport();
        });
    }

    void PlayData::initPlayEvents() {
        // Update progress
        PlayEventsAndSummaries pdmData = this->pdmThread.get();
        if (this->progressCallback) {
            this->currentProgress.store(this->currentProgress.load() + 1);
            this->progressCallback(this->currentProgress.load(), this->maxProgress.load());
        }

        PlayEventsAndSummaries impData = this->impThread.get();
        if (this->progressCallback) {
            this->currentProgress.store(this->currentProgress.load() + 1);
            this->progressCallback(this->currentProgress.load(), this->maxProgress.load());
        }

        this->summaries = impData.second;
        this->events = pdmData.first;
        for (PlayEvent * event : impData.first) {
            std::vector<PlayEvent *>::iterator it = std::find_if(pdmData.first.begin(), pdmData.first.end(), [event](PlayEvent * pot) {
                return (event->type == pot->type && event->titleID == pot->titleID &&
                        event->eventType == pot->eventType && event->clockTimestamp == pot->clockTimestamp && event->steadyTimestamp == pot->steadyTimestamp);
            });

            // Copy event or delete if duplicate
            if (it == pdmData.first.end()) {
                this->events.emplace_back(event);
            } else {
                delete event;
            }
        }
        if (this->progressCallback) {
            this->currentProgress.store(this->currentProgress.load() + 1);
            this->progressCallback(this->currentProgress.load(), this->maxProgress.load());
        }

        pdmData.first.clear();
        impData.first.clear();
    }

    void PlayData::setProgressCallback(ProgressCallback callback) {
        this->progressCallback = callback;
    }

    int PlayData::getCurrentProgress() const {
        return this->currentProgress.load();
    }

    void PlayData::setCurrentProgress(int current) {
        this->currentProgress.store(current);
    }

    int PlayData::getMaxProgress() const {
        return this->maxProgress.load();
    }

    void PlayData::setMaxProgress(int max) {
        this->maxProgress.store(max);
    }

    std::vector<Title *> PlayData::getMissingTitles(std::vector<Title *> passed) {
        // Iterate over events and summaries, creating title objects for
        // titles not present in passed vector
        std::vector <Title *> missing;

        for (std::pair<u64, std::string> title : this->importTitles) {
            std::vector<Title *>::iterator it = std::find_if(passed.begin(), passed.end(), [title](Title * t) {
                return (title.first == t->titleID());
            });
            if (it == passed.end()) {
                missing.emplace_back(new Title(title.first, title.second));
            }
        }

        return missing;
    }

    std::vector<PlayEvent> PlayData::getPlayEvents(u64 start, u64 end, TitleID titleID, AccountUid userID) {
        std::vector<PlayEvent> events;

        // Get a vector of PD_Sessions -> should only be one if the provided timestamps are correct
        std::vector<PD_Session> sessions = this->getPDSessions(titleID, userID, start, end);
        for (size_t i = 0; i < sessions.size(); i++) {
            for (size_t j = sessions[i].index; j < sessions[i].index + sessions[i].num; j++) {
                // Ignore repeated OutFocus events
                if (j > 0 && this->events[j]->eventType == Applet_OutFocus && this->events[j-1]->eventType == Applet_OutFocus) {
                    continue;
                }
                events.emplace_back(*this->events[j]);
            }
        }

        return events;
    }

    std::vector<TitleID> PlayData::getPlayedTitleIDs() {
        return this->playedIDs;
    }

    std::vector<PlaySession> PlayData::getPlaySessionsForUser(TitleID titleID, AccountUid userID) {
        // Get list of pd_sessions
        struct tm end = Utils::Time::getTmForCurrentTime();
        std::vector<PD_Session> pd_sessions = this->getPDSessions(titleID, userID, 0, std::mktime(&end));

        // Create PlaySessions for each PD_Session
        std::vector<PlaySession> sessions;
        for (size_t i = 0; i < pd_sessions.size(); i++) {
            struct PlaySession p;
            p.startTimestamp = 0;
            p.endTimestamp = 0;

            // Get start and end timestamps
            for (size_t j = pd_sessions[i].index; j < pd_sessions[i].index + pd_sessions[i].num; j++) {
                switch (this->events[j]->eventType) {
                    // Ignore account events
                    case Account_Active:
                    case Account_Inactive:
                    case Applet_InFocus:
                        break;

                    // Set start/end timestamps
                    case Applet_Launch:
                        p.startTimestamp = this->events[j]->clockTimestamp;
                        break;

                    case Applet_Exit:
                        p.endTimestamp = this->events[j]->clockTimestamp;
                        break;


                    case Applet_OutFocus:
                        p.endTimestamp = this->events[j]->clockTimestamp;   // In case of a firmware crash there is no Applet_Exit event logged

                        // Move to last out focus (I don't know why the log has multiple)
                        while (j+1 < this->events.size()) {
                            if (this->events[j+1]->eventType == Applet_OutFocus) {
                                j++;
                            } else {
                                break;
                            }
                        }
                        break;
                }
            }

            // Get playtime
            RecentPlayStatistics * rps = countPlaytime(pd_sessions, p.startTimestamp, p.endTimestamp);
            p.playtime = rps->playtime;
            delete rps;

            sessions.emplace_back(p);
        }

        return sessions;
    }

    RecentPlayStatistics * PlayData::getRecentStatisticsForUser(u64 start_ts, u64 end_ts, AccountUid userID) {
        return this->countPlaytime(this->getPDSessions(0, userID, start_ts, end_ts), start_ts, end_ts);
    }

    RecentPlayStatistics * PlayData::getRecentStatisticsForTitleAndUser(TitleID titleID, u64 start_ts, u64 end_ts, AccountUid userID) {
        RecentPlayStatistics * s = this->countPlaytime(this->getPDSessions(titleID, userID, start_ts, end_ts), start_ts, end_ts);
        s->titleID = titleID;
        return s;
    }

    PlayStatistics * PlayData::getStatisticsForUser(TitleID titleID, AccountUid userID) {
        PdmPlayStatistics tmp{};
        Result rc = pdmqryQueryPlayStatisticsByApplicationIdAndUserAccountId(titleID, userID, false, &tmp);
        PlayStatistics * stats = new PlayStatistics{};
        stats->titleID = titleID;
        if (R_SUCCEEDED(rc) && tmp.first_timestamp_user != 0 && tmp.last_timestamp_user != 0) {
            stats->firstPlayed = tmp.first_timestamp_user;
            stats->lastPlayed = tmp.last_timestamp_user;
        } else {
            // No per-account statistics: fall back to the console-wide statistics
            // (this is where sessions without a user selection are counted), then
            // to the imported summaries.
            PdmPlayStatistics global{};
            Result rcGlobal = pdmqryQueryPlayStatisticsByApplicationId(titleID, false, &global);
            if (R_SUCCEEDED(rcGlobal) && global.first_timestamp_user != 0 && global.last_timestamp_user != 0) {
                stats->firstPlayed = global.first_timestamp_user;
                stats->lastPlayed = global.last_timestamp_user;
            } else {
                auto it = std::find_if(this->summaries.begin(), this->summaries.end(), [titleID](auto s){ return (s->titleID == titleID); });
                if (it != this->summaries.end()) {
                    stats->firstPlayed = (*it)->firstPlayed;
                    stats->lastPlayed = (*it)->lastPlayed;
                }
            }
        }

        if (R_SUCCEEDED(rc)) {
            stats->playtime = tmp.playtime / 1000 / 1000 / 1000; //the unit of playtime in PdmPlayStatistics is ns
            stats->launches = tmp.total_launches;
        }
        return stats;
    }

    PlayData::~PlayData() {
        for (PlayEvent * event : this->events) {
            delete event;
        }
        for (PlayStatistics * stats : this->summaries) {
            delete stats;
        }
    }
};
