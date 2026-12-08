#include "mmtsRecorder.h"

#include "mmtsMapWriter.h"
#include "filePathSafety.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace MmtsRecorder {
namespace {

struct Session {
    uint32_t id = 0;
    std::filesystem::path path;
    std::filesystem::path mapPath;
    std::ofstream decodedStream;
    MmtTlv::MmtsMapWriter mapWriter;
    bool failed = false;
    bool fallbackUsed = false;
    bool stopped = false;
};

std::mutex g_mutex;
std::map<uint32_t, std::unique_ptr<Session>> g_sessions;
// Sessions that Stop() is finishing outside g_mutex. They no longer receive
// data, but their media and map paths stay reserved until the final map write
// and media close are done. Only path and mapPath are read through these.
std::vector<const Session*> g_closingSessions;
uint32_t g_nextSessionId = 1;

uint32_t AllocateSessionId()
{
    for (uint32_t i = 0; i < UINT32_MAX; ++i) {
        uint32_t id = g_nextSessionId++;
        if (id == 0) {
            id = g_nextSessionId++;
        }
        if (g_sessions.find(id) == g_sessions.end()) {
            return id;
        }
    }
    return 0;
}

bool PathInUse(const Session& session, const std::filesystem::path& savePath,
    const std::filesystem::path& mapPath)
{
    return sameFilePath(savePath, session.path) ||
        sameFilePath(savePath, session.mapPath) ||
        sameFilePath(mapPath, session.path) ||
        sameFilePath(mapPath, session.mapPath);
}

bool Exists(const std::filesystem::path& path)
{
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

bool PrepareParent(const std::filesystem::path& path)
{
    std::error_code ec;
    std::filesystem::path parent = path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return false;
        }
    }
    return true;
}

void MarkSessionFailed(Session& session)
{
    session.failed = true;
}

void CloseStream(std::ofstream& stream)
{
    if (stream.is_open()) {
        stream.flush();
        stream.close();
    }
}

void FinishSession(Session& session)
{
    CloseStream(session.decodedStream);
    if (session.mapWriter.isOpen()) {
        session.mapWriter.close();
    }
    session.stopped = true;
}

} // namespace

bool Start(const wchar_t* path, bool overwrite, uint32_t* sessionId)
{
    if (path == nullptr || path[0] == L'\0' || sessionId == nullptr) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_mutex);

    std::filesystem::path savePath;
    try {
        // Keep identities stable if the host changes its working directory.
        savePath = std::filesystem::absolute(path).lexically_normal();
        const auto mapPath = std::filesystem::path(savePath.wstring() + L"map");
        for (const auto& [id, session] : g_sessions) {
            if (PathInUse(*session, savePath, mapPath)) {
                return false;
            }
        }
        for (const Session* session : g_closingSessions) {
            if (PathInUse(*session, savePath, mapPath)) {
                return false;
            }
        }
    }
    catch (const std::filesystem::filesystem_error&) {
        return false;
    }
    std::filesystem::path mapPath = savePath;
    mapPath += L"map";
    if (!PrepareParent(savePath)) {
        return false;
    }
    if (!overwrite && Exists(savePath)) {
        return false;
    }
    if (!overwrite && Exists(mapPath)) {
        return false;
    }

    uint32_t id = AllocateSessionId();
    if (id == 0) {
        return false;
    }

    if (overwrite) {
        std::error_code ec;
        std::filesystem::remove(savePath, ec);
        if (ec) {
            return false;
        }
        std::filesystem::remove(mapPath, ec);
        if (ec) {
            return false;
        }
    }

    auto session = std::make_unique<Session>();
    session->id = id;
    session->path = savePath;
    session->mapPath = mapPath;
    session->decodedStream.open(savePath, std::ios::binary);
    if (!session->decodedStream.is_open()) {
        return false;
    }
    if (!session->mapWriter.open(mapPath)) {
        CloseStream(session->decodedStream);
        std::error_code removeEc;
        std::filesystem::remove(savePath, removeEc);
        return false;
    }

    *sessionId = id;
    g_sessions.emplace(id, std::move(session));
    return true;
}

void Stop(uint32_t sessionId)
{
    std::unique_ptr<Session> session;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_sessions.find(sessionId);
        if (it == g_sessions.end()) {
            return;
        }
        session = std::move(it->second);
        g_sessions.erase(it);
        // Keep both paths reserved until the final map write and media close
        // complete, without holding g_mutex through that I/O: the demuxer
        // thread feeds the other sessions under it.
        g_closingSessions.push_back(session.get());
    }

    FinishSession(*session);

    std::lock_guard<std::mutex> lock(g_mutex);
    g_closingSessions.erase(
        std::find(g_closingSessions.begin(), g_closingSessions.end(), session.get()));
}

bool GetStatus(uint32_t sessionId, uint32_t* actualMode, bool* failed, bool* fallbackUsed)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_sessions.find(sessionId);
    if (it == g_sessions.end()) {
        return false;
    }

    const Session& session = *it->second;
    if (actualMode) {
        *actualMode = session.failed ? ActualModeFailed :
            session.fallbackUsed ? ActualModeRawFallback : ActualModeDecoded;
    }
    if (failed) {
        *failed = session.failed;
    }
    if (fallbackUsed) {
        *fallbackUsed = session.fallbackUsed;
    }
    return true;
}

void WriteDecoded(const uint8_t* data, size_t size)
{
    if (data == nullptr || size == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& item : g_sessions) {
        Session& session = *item.second;
        if (session.failed) {
            continue;
        }
        session.decodedStream.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
        if (!session.decodedStream) {
            MarkSessionFailed(session);
            continue;
        }
        session.mapWriter.noteOutputPacket(size);
    }
}

void MarkDecodeFailure()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& item : g_sessions) {
        item.second->fallbackUsed = true;
    }
}

void OnVideoData(const MmtTlv::MmtStream& stream, const MmtTlv::MfuData& mfu)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& item : g_sessions) {
        item.second->mapWriter.onVideoData(stream, mfu);
    }
}

void OnAudioData(const MmtTlv::MmtStream& stream, const MmtTlv::MfuData& mfu)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& item : g_sessions) {
        item.second->mapWriter.onAudioData(stream, mfu);
    }
}

void OnSubtitleData(const MmtTlv::MmtStream& stream, const MmtTlv::MfuData& mfu)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& item : g_sessions) {
        item.second->mapWriter.onSubtitleData(stream, mfu);
    }
}

void OnMpt(const MmtTlv::Mpt& mpt, MmtTlv::MmtTlvDemuxer* demuxer)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& item : g_sessions) {
        if (demuxer) {
            item.second->mapWriter.setDemuxer(*demuxer);
        }
        item.second->mapWriter.onMpt(mpt);
    }
}

} // namespace MmtsRecorder
