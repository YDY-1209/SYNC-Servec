#pragma once
#ifndef FILESYNC_CLIENT_H
#define FILESYNC_CLIENT_H

// 防止Windows的min/max宏与std::min/std::max冲突
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <iostream>
#include <string>
#include <vector>
#include <map>
#include <unordered_map>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <atomic>
#include <thread>
#include <mutex>
#include <functional>
#include <WinSock2.h>
#include <ws2tcpip.h>  // 包含getaddrinfo
#include <Windows.h>

#pragma comment(lib, "ws2_32.lib")

namespace fs = std::filesystem;

// 文件信息结构体
struct FileInfo {
    std::string path;
    uint64_t size;
    std::chrono::system_clock::time_point lastModified;
    std::string hash;

    FileInfo() : size(0) {}
    FileInfo(const std::string& p, uint64_t s,
        const std::chrono::system_clock::time_point& mod)
        : path(p), size(s), lastModified(mod) {
    }
};

// 块信息结构体（用于增量传输）
struct BlockInfo {
    uint32_t blockIndex;
    uint32_t blockSize;
    uint64_t checksum;
};

// 同步操作类型
enum class SyncOperation {
    Upload,
    Download,
    DeleteLocal,
    DeleteServer,
    None
};

// 同步任务结构
struct SyncTask {
    SyncOperation operation;
    FileInfo fileInfo;
    std::string serverPath;
};

class FileSyncClient {
private:
    std::string serverAddress;
    int serverPort;
    std::string localFolder;
    SOCKET clientSocket;
    std::atomic<bool> isConnected;
    std::atomic<bool> stopRequested;

    std::mutex syncMutex;
    std::thread syncThread;

    // 静态成员变量声明
    static bool winsockInitialized;

public:
    FileSyncClient(const std::string& folder, const std::string& address = "127.0.0.1", int port = 8080);
    ~FileSyncClient();

    bool connectToServer();
    void disconnect();
	bool syncFolder();//执行一次同步操作，先生成本地文件树，获取远程文件树，比较并执行同步任务
    void startAutoSync(int intervalSeconds = 30);
    void stopAutoSync();

    // 新增：生成简易文件清单
	bool generateFileManifest();//根据文件树生成清单的本地文件
    bool fileExists(const std::string& filePath);
    std::vector<FileInfo> parseManifest(const std::string& manifestPath);
    std::vector<SyncTask> compareWithManifest(
        const std::vector<FileInfo>& local,
        const std::vector<FileInfo>& manifest);
    std::vector<FileInfo> generateFileTree(const std::string& folderPath);//遍历文件夹生成文件树
    bool deleteLocalFile(const std::string& localPath);
    bool deleteServerFile(const std::string& serverPath);
    std::string formatFileSize(uint64_t size);
   bool Check_status();
   std::vector<SyncTask> excludeCommonServerPaths(
       const std::vector<SyncTask>& tasks1,
       const std::vector<SyncTask>& tasks2);

   bool writeManifestFile(
       const std::string& manifestPath,
       const std::unordered_map<std::string, FileInfo>& manifestMap);
   FileInfo getFileInfo(const std::string& filePath);
   bool push();
   bool pull();



private:
    // 文件遍历相关

    std::string calculateFileHash(const std::string& filePath);
    uint64_t calculateBlockChecksum(const std::vector<char>& data, uint32_t size);
    std::vector<BlockInfo> parseServerBlocksInfo(uint32_t expectedBlockSize);
	std::vector<FileInfo> parseManifestResponse(const std::string& manifestData);//解析从服务器接收到的清单数据，生成文件树
    // TCP 接收缓冲区，解决粘包问题
    std::string recvBuffer;
    bool recvRawBytes(char* out, uint32_t size);

    // 网络通信相关
    bool sendFile(const std::string& localPath, const std::string& serverPath, std::chrono::system_clock::time_point);
    bool sendFileResume(const std::string& localPath, const std::string& serverPath, std::chrono::system_clock::time_point);
    bool sendFileDelta(const std::string& localPath, const std::string& serverPath, std::chrono::system_clock::time_point);
    bool receiveFile(const std::string& serverPath, const std::string& localPath);
    bool receiveFileResume(const std::string& serverPath, const std::string& localPath);
    bool receiveFileDelta(const std::string& serverPath, const std::string& localPath);
    bool sendCommand(const std::string& command);
    std::string receiveResponse(bool waitForManifestEnd );
    std::string receiveResponse();


    // 同步逻辑相关
    std::vector<SyncTask> compareManifestswithRemote(const std::vector<FileInfo>& manifest,
		const std::vector<FileInfo>& remote);//比较本地和远程清单，生成同步任务列表
	bool performSync(const std::vector<SyncTask>& tasks);//执行同步任务列表

    // 完整性校验
    bool verifyFileIntegrity(const std::string& filePath, const std::string& expectedHash);
    uint64_t getFileSize(const std::string& filePath);

    // 辅助函数
    static std::chrono::system_clock::time_point fileTimeToSystemClock(const fs::file_time_type& ft);
    std::string formatTimePoint(const std::chrono::system_clock::time_point& tp);
    fs::file_time_type systemClockToFileTime(const std::chrono::system_clock::time_point& sys_tp_utc8);
    bool setFileLastModified(const std::string& filePath,
        const std::chrono::system_clock::time_point& lastModifiedUtc8);
};

#endif