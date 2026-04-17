#pragma once
#ifndef FILESYNC_SERVER_H
#define FILESYNC_SERVER_H

#include <iostream>
#include <string>
#include <map>
#include <vector>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <atomic>
#include <thread>
#include <mutex>
#include <queue>
#include <condition_variable>
#include <WinSock2.h>
#include <ws2tcpip.h>
#include <Windows.h>

// #pragma comment(lib, "ws2_32.lib")

namespace fs = std::filesystem;

// 客户端连接信息
struct ClientConnection {
    SOCKET socket;
    sockaddr_in address;
    std::thread thread;
    std::atomic<bool> active;

    ClientConnection() : socket(INVALID_SOCKET), active(false) {
        memset(&address, 0, sizeof(address));
    }
};

// 文件信息结构体（与客户端保持一致）
struct FileInfo {
    std::string path;
    uint64_t size;
    std::chrono::system_clock::time_point lastModified;
    std::string hash;
};

// 块信息结构体（用于增量传输）
struct BlockInfo {
    uint32_t blockIndex;
    uint32_t blockSize;
    uint64_t checksum;
};

class FileSyncServer {
private:
    int serverPort;
    std::string baseDirectory;
    SOCKET listenSocket;
    std::atomic<bool> isRunning;

    std::thread acceptThread;
    std::mutex clientsMutex;
    std::vector<std::unique_ptr<ClientConnection>> clients;

    std::mutex filesMutex;
    std::map<std::string, FileInfo> serverFiles;

public:
    FileSyncServer(int port = 8080, const std::string& baseDir = "C:\\FileSyncServer");
    ~FileSyncServer();

    bool start();
    void stop();
    bool isServerRunning() const { return isRunning; }

    // 修改：这两个函数需要改为公有，以便在main函数中调用
    void updateFileManifest();
    void saveFileManifest();

private:
    void acceptConnections();
    void handleClient(ClientConnection* client);
    void processCommand(SOCKET clientSocket, const std::string& command);

    // 命令处理器
    void handleUpload(SOCKET clientSocket, const std::string& filePath, uint64_t fileSize,std::string lastModifiy_string);
    void handleDownload(SOCKET clientSocket, const std::string& filePath);
    void handleGetManifest(SOCKET clientSocket);
    void handleDelete(SOCKET clientSocket, const std::string& filePath);
    void handleQuit(SOCKET clientSocket);

    // 增量传输命令处理器
    void handleResumeUpload(SOCKET clientSocket, const std::string& filePath, uint64_t totalSize, const std::string& lastModified);
    void handleDeltaUpload(SOCKET clientSocket, const std::string& filePath, uint64_t totalSize, const std::string& lastModified);
    void handleResumeDownload(SOCKET clientSocket, const std::string& filePath, uint64_t clientOffset);
    void handleDeltaDownload(SOCKET clientSocket, const std::string& filePath);

    // per-socket 接收缓冲区，解决 TCP 粘包问题
    std::map<SOCKET, std::string> recvBuffers;

    // 辅助函数
    bool sendResponse(SOCKET clientSocket, const std::string& response);
    std::string receiveCommand(SOCKET clientSocket);
    bool receiveRawBytes(SOCKET clientSocket, char* buf, uint32_t size);
    bool receiveFileData(SOCKET clientSocket, const std::string& filePath, uint64_t fileSize);
    bool receiveFileDataAppend(SOCKET clientSocket, const std::string& filePath, uint64_t totalSize, uint64_t offset);
    bool sendFileData(SOCKET clientSocket, const std::string& filePath);
    bool sendFileDataFromOffset(SOCKET clientSocket, const std::string& filePath, uint64_t offset);

    // 增量传输辅助函数
    std::vector<BlockInfo> calculateBlockChecksums(const std::string& filePath, uint32_t blockSize);
    bool applyDeltaBlocks(SOCKET clientSocket, const std::string& filePath, uint64_t totalSize, uint32_t blockSize);
    bool sendDeltaBlocks(SOCKET clientSocket, const std::string& filePath,
                         const std::map<uint32_t, uint64_t>& clientChecksums,
                         uint32_t blockSize, uint64_t totalSize);

    // 文件管理
    void loadFileManifest();
    std::string calculateFileHash(const std::string& filePath);

    // 时间转换辅助函数
    static std::chrono::system_clock::time_point fileTimeToSystemClock(const fs::file_time_type& ft);
    std::string formatTimePoint(const std::chrono::system_clock::time_point& tp);
    bool setFileLastModified(const std::string& filePath,
        const std::chrono::system_clock::time_point& lastModifiedUtc8);
    fs::file_time_type systemClockToFileTime(const std::chrono::system_clock::time_point& sys_tp_utc8);
    // 清理函数
    void cleanupClient(ClientConnection* client);
};

#endif