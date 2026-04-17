#include "FileSyncClient.h"
#include <iostream>
#include <sstream>
#include <iomanip>
#include <random>
#include <algorithm>
#include<unordered_set>
#include <chrono>




// 防止Windows的min/max宏与std::min/std::max冲突
#ifndef NOMINMAX
#define NOMINMAX
#endif

bool FileSyncClient:: fileExists(const std::string& filePath) {
    try {
        return fs::exists(filePath) && fs::is_regular_file(filePath);
    }
    catch (const std::exception&) {
        return false;
    }
}

// 初始化静态成员变量
bool FileSyncClient::winsockInitialized = false;

// 辅助函数：将文件系统时间转换为系统时钟时间
std::chrono::system_clock::time_point FileSyncClient::fileTimeToSystemClock(const fs::file_time_type& ft) {
    auto file_duration = ft.time_since_epoch();

    // 获取当前时间在两个时钟中的表示
    static auto system_now = std::chrono::system_clock::now();
    static auto file_now = fs::file_time_type::clock::now();

    // 计算文件系统epoch和UNIX epoch之间的偏移
    static bool offset_calculated = false;
    static std::chrono::system_clock::duration offset;

    if (!offset_calculated) {
        // 假设file_now对应system_now
        // 计算文件系统duration对应的系统时钟duration
        offset = std::chrono::duration_cast<std::chrono::system_clock::duration>(
            file_now.time_since_epoch() - (system_now.time_since_epoch() +
                std::chrono::hours(8))); // 减去时区偏移
        offset_calculated = true;
    }

    // 转换：文件系统duration - offset = 系统时钟duration
    auto system_duration = std::chrono::duration_cast<std::chrono::system_clock::duration>(
        file_duration) - offset;

    return std::chrono::system_clock::time_point(system_duration);
}

FileSyncClient::FileSyncClient(const std::string& folder, const std::string& address, int port)
    : localFolder(folder), serverAddress(address), serverPort(port),
    clientSocket(INVALID_SOCKET), isConnected(false), stopRequested(false) {

    // 初始化Winsock（只需要一次）
    if (!winsockInitialized) {
        WSADATA wsaData;
        if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
            std::cerr << "WSAStartup failed: " << WSAGetLastError() << std::endl;
        }
        else {
            winsockInitialized = true;
        }
    }
}

FileSyncClient::~FileSyncClient() {
    stopAutoSync();
    disconnect();
}

bool FileSyncClient::connectToServer() {
    if (isConnected) {
        return true;
    }

    // 创建socket
    clientSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (clientSocket == INVALID_SOCKET) {
        std::cerr << "Socket creation failed: " << WSAGetLastError() << std::endl;
        return false;
    }

    // 设置服务器地址
    sockaddr_in serverAddr;
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(serverPort);

    // 转换IP地址 - 使用getaddrinfo替代gethostbyname
    addrinfo hints = {}, * result = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    std::string portStr = std::to_string(serverPort);

    // 使用getaddrinfo获取地址信息
    if (getaddrinfo(serverAddress.c_str(), portStr.c_str(), &hints, &result) != 0) {
        std::cerr << "Failed to get address info for " << serverAddress << ": " << WSAGetLastError() << std::endl;
        closesocket(clientSocket);
        clientSocket = INVALID_SOCKET;
        return false;
    }

    // 尝试连接每个地址，直到成功
    bool connected = false;
    for (addrinfo* ptr = result; ptr != nullptr; ptr = ptr->ai_next) {
        if (ptr->ai_family == AF_INET) {
            sockaddr_in* addr = reinterpret_cast<sockaddr_in*>(ptr->ai_addr);
            serverAddr.sin_addr = addr->sin_addr;

            // 设置超时
            int timeout = 5000; // 5秒
            setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout));
            setsockopt(clientSocket, SOL_SOCKET, SO_SNDTIMEO, (char*)&timeout, sizeof(timeout));

            // 连接服务器
            if (connect(clientSocket, (sockaddr*)&serverAddr, sizeof(serverAddr)) != SOCKET_ERROR) {
                connected = true;
                break;
            }
        }
    }

    freeaddrinfo(result);

    if (!connected) {
        std::cerr << "Connection failed to " << serverAddress << ":" << serverPort
            << " - Error: " << WSAGetLastError() << std::endl;
        closesocket(clientSocket);
        clientSocket = INVALID_SOCKET;
        return false;
    }

    isConnected = true;
    std::cout << "Connected to server " << serverAddress << ":" << serverPort << std::endl;
    return true;
}

void FileSyncClient::disconnect() {
    if (isConnected && clientSocket != INVALID_SOCKET) {
        sendCommand("QUIT");
        closesocket(clientSocket);
        clientSocket = INVALID_SOCKET;
        isConnected = false;
        std::cout << "Disconnected from server" << std::endl;
    }
}

std::vector<FileInfo> FileSyncClient::generateFileTree(const std::string& folderPath) {
    std::vector<FileInfo> fileList;

    try {
        // 确保文件夹存在
        if (!fs::exists(folderPath)) {
            std::cout << "Creating directory: " << folderPath << std::endl;
            fs::create_directories(folderPath);
            return fileList;
        }

        // 递归遍历文件夹
        for (const auto& entry : fs::recursive_directory_iterator(folderPath)) {
            if (entry.is_regular_file()) {
                try {
                    FileInfo info;
                    info.path = fs::absolute(entry.path()).string();
                    info.size = entry.file_size();

                    // 修复：使用兼容C++17的时间转换方法
                    auto ft = fs::last_write_time(entry);
                    info.lastModified = fileTimeToSystemClock(ft);

                    info.hash = calculateFileHash(info.path);

                    // 获取相对路径（相对于同步文件夹）
                    std::string relativePath = fs::relative(info.path, folderPath).string();
                    // Windows路径分隔符统一为'/'
                    std::replace(relativePath.begin(), relativePath.end(), '\\', '/');

                    fileList.push_back(info);
                }
                catch (const fs::filesystem_error& ex) {
                    std::cerr << "Error processing file " << entry.path() << ": " << ex.what() << std::endl;
                }
            }
        }
    }
    catch (const fs::filesystem_error& ex) {
        std::cerr << "Error traversing directory " << folderPath << ": " << ex.what() << std::endl;
    }

    return fileList;
}

std::string FileSyncClient::calculateFileHash(const std::string& filePath) {
    fs::path path(filePath);
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return "";
    }

    // 简单的校验和：文件大小 + 字节和
    unsigned long long checksum = 0;
    unsigned long long byteSum = 0;
    unsigned long long byteCount = 0;
    char buffer[8192];

    while (file.read(buffer, sizeof(buffer))) {
        for (int i = 0; i < file.gcount(); i++) {
            byteSum += static_cast<unsigned char>(buffer[i]);
            byteCount++;
        }
    }

    // 处理最后一块
    for (int i = 0; i < file.gcount(); i++) {
        byteSum += static_cast<unsigned char>(buffer[i]);
        byteCount++;
    }

    // 组合：文件大小 + 字节和
    checksum = (byteCount << 32) | (byteSum & 0xFFFFFFFF);

    // 转换为十六进制字符串
    std::stringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(16) << checksum;
    return ss.str();
}

bool FileSyncClient::sendFile(const std::string& localPath, const std::string& serverPath, std::chrono::system_clock::time_point lastModify) {
    if (!isConnected) {
        std::cerr << "Not connected to server" << std::endl;
        return false;
    }

    // 小文件直接全量上传，大文件优先尝试块差异传输，失败后回退断点续传
    uint64_t fileSize = getFileSize(localPath);
    if (fileSize <= 1024 * 1024) {
        return sendFileResume(localPath, serverPath, lastModify); // 对小文件 resume 与全量效果一致
    }

    // 先探测服务端是否有该文件，决定走 Delta 还是直接全量
    // sendFileDelta 返回 false 有两种情况：
    //   1. NO_BASE_FILE：服务端无此文件，socket 干净，直接 fallback，不清空缓冲区
    //   2. Delta 过程中失败：socket 可能有脏数据（ERROR 响应），需要清空后再 fallback
    bool socketDirty = false;
    if (sendFileDelta(localPath, serverPath, lastModify)) {
        return true;
    }

    // 判断 socket 是否有脏数据：recvBuffer 非空或 socket 有待读数据
    {
        u_long available = 0;
        ioctlsocket(clientSocket, FIONREAD, &available);
        socketDirty = !recvBuffer.empty() || (available > 0);
    }

    if (socketDirty) {
        // socket 有脏数据，说明 Delta 传输过程中真正出错了
        std::cout << "Delta upload failed, fallback to full upload: " << serverPath << std::endl;
    } else {
        // socket 干净，说明是服务端返回了 NO_BASE_FILE（文件不存在，首次上传）
        std::cout << "No base file on server, using full upload: " << serverPath << std::endl;
    }

    if (socketDirty) {
        // 清空接收缓冲区，避免 delta 的 ERROR 响应污染 resume 流程
        recvBuffer.clear();
        u_long available = 0;
        ioctlsocket(clientSocket, FIONREAD, &available);
        while (available > 0) {
            char tmp[4096];
            int n = recv(clientSocket, tmp, static_cast<int>(std::min<u_long>(available, sizeof(tmp))), 0);
            if (n <= 0) break;
            available -= n;
        }
    }

    return sendFileResume(localPath, serverPath, lastModify);
}

bool FileSyncClient::sendFileResume(const std::string& localPath, const std::string& serverPath,
    std::chrono::system_clock::time_point lastModify) {
    if (!isConnected) {
        std::cerr << "Not connected to server" << std::endl;
        return false;
    }

    fs::path path(localPath);
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        std::cerr << "Cannot open file: " << localPath << std::endl;
        return false;
    }

    uint64_t fileSize = static_cast<uint64_t>(file.tellg());

    std::stringstream command;
    // 协议格式: RESUME_UPLOAD <fileSize> <date> <time> <filePath（可含空格）>
    command << "RESUME_UPLOAD " << fileSize << " " << formatTimePoint(lastModify) << " " << serverPath;
    if (!sendCommand(command.str())) {
        return false;
    }

    std::string response = receiveResponse();
    if (response.find("RESUME_OFFSET ") != 0) {
        std::cerr << "Invalid RESUME_OFFSET response: " << response << std::endl;
        return false;
    }

    uint64_t offset = 0;
    try {
        offset = std::stoull(response.substr(14));
    }
    catch (...) {
        std::cerr << "Failed to parse resume offset: " << response << std::endl;
        return false;
    }

    if (offset > fileSize) {
        std::cerr << "Invalid offset from server: " << offset << std::endl;
        return false;
    }

    file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);

    const size_t bufferSize = 8192;
    char buffer[bufferSize];
    uint64_t totalSent = offset;

    while (file.read(buffer, bufferSize) || file.gcount() > 0) {
        int bytesToSend = static_cast<int>(file.gcount());
        int sentOffset = 0;

        while (sentOffset < bytesToSend) {
            int bytesSent = send(clientSocket, buffer + sentOffset, bytesToSend - sentOffset, 0);
            if (bytesSent == SOCKET_ERROR || bytesSent == 0) {
                std::cerr << "Send failed: " << WSAGetLastError() << std::endl;
                return false;
            }
            sentOffset += bytesSent;
        }

        totalSent += bytesToSend;

        if (fileSize > 0) {
            int progress = static_cast<int>((totalSent * 100) / fileSize);
            std::cout << "\rResume uploading " << serverPath << ": " << progress << "%" << std::flush;
        }
    }

    std::cout << std::endl;
    file.close();

    // 等待服务端写盘并返回 SUCCESS，临时延长超时至 60 秒
    {
        int longTimeout = 60000;
        setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, (char*)&longTimeout, sizeof(longTimeout));
    }
    response = receiveResponse();
    {
        int normalTimeout = 5000;
        setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, (char*)&normalTimeout, sizeof(normalTimeout));
    }

    if (response.find("SUCCESS") == std::string::npos) {
        std::cerr << "Upload failed, server response: " << response << std::endl;
        return false;
    }
    return true;
}

uint64_t FileSyncClient::calculateBlockChecksum(const std::vector<char>& data, uint32_t size) {
    uint64_t byteSum = 0;
    for (uint32_t i = 0; i < size; i++) {
        byteSum += static_cast<unsigned char>(data[i]);
    }
    return (static_cast<uint64_t>(size) << 32) | (byteSum & 0xFFFFFFFF);
}

std::vector<BlockInfo> FileSyncClient::parseServerBlocksInfo(uint32_t expectedBlockSize) {
    std::vector<BlockInfo> blocks;

    while (true) {
        std::string line = receiveResponse();
        if (line.empty()) return {};
        if (line == "BLOCKS_END") break;

        size_t sep = line.find('|');
        if (sep == std::string::npos) {
            std::cerr << "Invalid block line: " << line << std::endl;
            return {};
        }

        try {
            BlockInfo bi;
            bi.blockIndex = static_cast<uint32_t>(std::stoul(line.substr(0, sep)));
            bi.checksum = std::stoull(line.substr(sep + 1));
            bi.blockSize = expectedBlockSize;
            blocks.push_back(bi);
        }
        catch (...) {
            std::cerr << "Failed to parse block line: " << line << std::endl;
            return {};
        }
    }

    return blocks;
}

bool FileSyncClient::sendFileDelta(const std::string& localPath, const std::string& serverPath,
    std::chrono::system_clock::time_point lastModify) {
    if (!isConnected) {
        std::cerr << "Not connected to server" << std::endl;
        return false;
    }

    fs::path path(localPath);
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        std::cerr << "Cannot open file: " << localPath << std::endl;
        return false;
    }

    uint64_t fileSize = static_cast<uint64_t>(file.tellg());
    file.seekg(0, std::ios::beg);

    std::stringstream command;
    // 协议格式: DELTA_UPLOAD <fileSize> <date> <time> <filePath（可含空格）>
    command << "DELTA_UPLOAD " << fileSize << " " << formatTimePoint(lastModify) << " " << serverPath;
    if (!sendCommand(command.str())) {
        return false;
    }

    std::string infoLine = receiveResponse();

    // 服务端文件不存在，拒绝 Delta，回退全量上传（无脏数据残留）
    if (infoLine == "NO_BASE_FILE") {
        return false;
    }

    if (infoLine.find("BLOCKS_INFO ") != 0) {
        std::cerr << "Invalid BLOCKS_INFO response: " << infoLine << std::endl;
        return false;
    }

    std::istringstream iss(infoLine.substr(12));
    uint32_t serverBlockCount = 0;
    uint32_t blockSize = 0;
    if (!(iss >> serverBlockCount >> blockSize) || blockSize == 0) {
        std::cerr << "Failed to parse BLOCKS_INFO: " << infoLine << std::endl;
        return false;
    }

    std::vector<BlockInfo> serverBlocks = parseServerBlocksInfo(blockSize);
    if (serverBlockCount > 0 && serverBlocks.empty()) {
        return false;
    }

    std::map<uint32_t, uint64_t> serverChecksumMap;
    for (const auto& b : serverBlocks) {
        serverChecksumMap[b.blockIndex] = b.checksum;
    }

    std::vector<std::pair<uint32_t, std::vector<char>>> changedBlocks;

    uint32_t blockIndex = 0;
    std::vector<char> buffer(blockSize);
    while (file) {
        file.read(buffer.data(), blockSize);
        std::streamsize bytesRead = file.gcount();
        if (bytesRead <= 0) break;

        std::vector<char> blockData(buffer.begin(), buffer.begin() + bytesRead);
        uint64_t localChecksum = calculateBlockChecksum(blockData, static_cast<uint32_t>(bytesRead));

        auto it = serverChecksumMap.find(blockIndex);
        if (it == serverChecksumMap.end() || it->second != localChecksum) {
            changedBlocks.push_back({ blockIndex, std::move(blockData) });
        }
        blockIndex++;
    }

    if (!sendCommand("CHANGED_BLOCKS " + std::to_string(changedBlocks.size()))) {
        return false;
    }

    for (const auto& blk : changedBlocks) {
        uint32_t idx = blk.first;
        const auto& data = blk.second;

        if (!sendCommand("BLOCK " + std::to_string(idx) + " " + std::to_string(data.size()))) {
            return false;
        }

        uint32_t sent = 0;
        while (sent < data.size()) {
            int n = send(clientSocket, data.data() + sent, static_cast<int>(data.size() - sent), 0);
            if (n == SOCKET_ERROR || n == 0) {
                std::cerr << "Send delta block failed: " << WSAGetLastError() << std::endl;
                return false;
            }
            sent += n;
        }
    }

    // 等待服务端应用所有块并返回 SUCCESS，临时延长超时至 60 秒
    {
        int longTimeout = 60000;
        setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, (char*)&longTimeout, sizeof(longTimeout));
    }
    std::string finalResp = receiveResponse();
    {
        int normalTimeout = 5000;
        setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, (char*)&normalTimeout, sizeof(normalTimeout));
    }
    if (finalResp.find("SUCCESS") == std::string::npos) {
        std::cerr << "Delta upload failed: " << finalResp << std::endl;
        return false;
    }

    uint32_t totalBlocks = static_cast<uint32_t>((fileSize + blockSize - 1) / blockSize);
    int percent = (totalBlocks > 0)
        ? static_cast<int>(changedBlocks.size() * 100 / totalBlocks)
        : 0;
    std::cout << "Delta upload completed: " << serverPath
        << " changed=" << changedBlocks.size() << "/" << totalBlocks
        << " blocks (" << percent << "%)" << std::endl;
    return true;
}

bool FileSyncClient::receiveFile(const std::string& serverPath, const std::string& localPath) {
    if (!isConnected) {
        std::cerr << "Not connected to server" << std::endl;
        return false;
    }

    // >10KB 的文件优先尝试增量下载，失败则断点续传，再失败全量
    uint64_t localSize = 0;
    if (fs::exists(localPath) && fs::is_regular_file(localPath)) {
        localSize = fs::file_size(localPath);
    }

    uint64_t remoteSize = 0; // 会在各子函数中获取

    if (localSize > 1024 * 10) {
        // 本地有文件，先尝试增量下载
        if (receiveFileDelta(serverPath, localPath)) {
            return true;
        }
        std::cout << "Delta download failed, fallback to resume download: " << serverPath << std::endl;
        recvBuffer.clear();
    }

    // 断点续传下载（本地无文件时 offset=0，等同于全量）
    return receiveFileResume(serverPath, localPath);
}

// 断点续传下载：写入 .tmp 临时文件，完成后原子重命名
bool FileSyncClient::receiveFileResume(const std::string& serverPath, const std::string& localPath) {
    std::string tmpPath = localPath + ".tmp";

    // 检查临时文件已有多少字节（断点续传的 offset）
    uint64_t localOffset = 0;
    if (fs::exists(tmpPath) && fs::is_regular_file(tmpPath)) {
        localOffset = fs::file_size(tmpPath);
    }

    // 发送 RESUME_DOWNLOAD <offset> <path>
    std::string command = "RESUME_DOWNLOAD " + std::to_string(localOffset) + " " + serverPath;
    if (!sendCommand(command)) return false;

    // 接收 RESUME_SIZE <totalSize> <confirmedOffset>
    std::string response = receiveResponse();
    if (response.find("RESUME_SIZE ") != 0) {
        std::cerr << "Invalid RESUME_SIZE response: " << response << std::endl;
        return false;
    }

    std::istringstream iss(response.substr(12));
    uint64_t fileSize = 0, confirmedOffset = 0;
    if (!(iss >> fileSize >> confirmedOffset)) {
        std::cerr << "Failed to parse RESUME_SIZE: " << response << std::endl;
        return false;
    }

    // 创建目录
    fs::path localFilePath(localPath);
    fs::create_directories(localFilePath.parent_path());

    // 写入临时文件（有 offset 则追加，否则新建）
    std::ofstream file(tmpPath,
        std::ios::binary | (confirmedOffset > 0 ? std::ios::app : std::ios::trunc));
    if (!file) {
        std::cerr << "Cannot open tmp file for writing: " << tmpPath << std::endl;
        return false;
    }

    // 告知服务端准备好
    if (!sendCommand("READY")) return false;

    if (confirmedOffset > 0) {
        std::cout << "Resume downloading " << serverPath
            << ": offset=" << confirmedOffset << "/" << fileSize << std::endl;
    }

    // 接收剩余数据
    const uint32_t chunkSize = 65536;
    uint64_t total = confirmedOffset;
    bool recvOk = true;
    std::vector<char> buffer(chunkSize);

    int longTimeout = 60000;
    setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, (char*)&longTimeout, sizeof(longTimeout));

    while (total < fileSize) {
        uint32_t toRecv = static_cast<uint32_t>(std::min<uint64_t>(chunkSize, fileSize - total));
        if (!recvRawBytes(buffer.data(), toRecv)) {
            recvOk = false;
            break;
        }
        file.write(buffer.data(), toRecv);
        total += toRecv;
        if (fileSize > 0) {
            int progress = static_cast<int>((total * 100) / fileSize);
            std::cout << "\rDownloading " << serverPath << ": " << progress << "%" << std::flush;
        }
    }
    std::cout << std::endl;
    file.close();

    int normalTimeout = 5000;
    setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, (char*)&normalTimeout, sizeof(normalTimeout));

    if (!recvOk || total != fileSize) {
        std::cerr << "Resume download failed: expected " << fileSize
            << ", received " << total << std::endl;
        // 保留 .tmp 文件，下次可以续传
        return false;
    }

    // 等待 DONE
    std::string done = receiveResponse();
    if (done != "DONE") {
        std::cerr << "Expected DONE after resume download, got: " << done << std::endl;
    }

    // 下载完整，原子重命名 .tmp -> 正式文件
    std::error_code ec;
    fs::rename(tmpPath, localPath, ec);
    if (ec) {
        // rename 失败（跨盘符等情况），尝试 copy + remove
        fs::copy_file(tmpPath, localPath, fs::copy_options::overwrite_existing, ec);
        if (!ec) fs::remove(tmpPath);
        else {
            std::cerr << "Failed to finalize download: " << ec.message() << std::endl;
            return false;
        }
    }

    return true;
}

// 增量下载：发送本地块校验，只接收变化块，在本地重建文件
bool FileSyncClient::receiveFileDelta(const std::string& serverPath, const std::string& localPath) {
    // 发送 DELTA_DOWNLOAD <path>
    std::string command = "DELTA_DOWNLOAD " + serverPath;
    if (!sendCommand(command)) return false;

    // 接收 DELTA_INFO <fileSize> <totalBlocks> <blockSize>
    std::string infoLine = receiveResponse();
    if (infoLine.find("ERROR") == 0) {
        std::cerr << "Delta download error: " << infoLine << std::endl;
        return false;
    }
    if (infoLine.find("DELTA_INFO ") != 0) {
        std::cerr << "Invalid DELTA_INFO response: " << infoLine << std::endl;
        return false;
    }

    std::istringstream iss(infoLine.substr(11));
    uint64_t fileSize = 0;
    uint32_t totalBlocks = 0, blockSize = 0;
    if (!(iss >> fileSize >> totalBlocks >> blockSize) || blockSize == 0) {
        std::cerr << "Failed to parse DELTA_INFO: " << infoLine << std::endl;
        return false;
    }

    // 读取本地文件块校验并发给服务端
    {
        std::ifstream localFile(localPath, std::ios::binary);
        std::vector<char> buf(blockSize);
        uint32_t idx = 0;
        while (localFile) {
            localFile.read(buf.data(), blockSize);
            std::streamsize bytesRead = localFile.gcount();
            if (bytesRead <= 0) break;

            uint64_t byteSum = 0;
            for (int i = 0; i < bytesRead; i++)
                byteSum += static_cast<unsigned char>(buf[i]);
            uint64_t checksum = (static_cast<uint64_t>(bytesRead) << 32) | (byteSum & 0xFFFFFFFF);

            if (!sendCommand(std::to_string(idx) + "|" + std::to_string(checksum))) return false;
            idx++;
        }
    }
    if (!sendCommand("CHECKSUMS_END")) return false;

    // 接收 CHANGED_BLOCKS <count>
    std::string changedLine = receiveResponse();
    if (changedLine.find("CHANGED_BLOCKS ") != 0) {
        std::cerr << "Invalid CHANGED_BLOCKS response: " << changedLine << std::endl;
        return false;
    }
    uint32_t changedCount = static_cast<uint32_t>(std::stoul(changedLine.substr(15)));

    // 将本地文件内容读入内存（用于重建）
    std::vector<std::vector<char>> blocks(totalBlocks);
    {
        std::ifstream localFile(localPath, std::ios::binary);
        std::vector<char> buf(blockSize);
        for (uint32_t i = 0; i < totalBlocks && localFile; i++) {
            localFile.read(buf.data(), blockSize);
            std::streamsize n = localFile.gcount();
            blocks[i].assign(buf.begin(), buf.begin() + n);
        }
    }

    // 延长超时
    int longTimeout = 60000;
    setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, (char*)&longTimeout, sizeof(longTimeout));

    // 接收变化块并替换
    for (uint32_t i = 0; i < changedCount; i++) {
        std::string blockLine = receiveResponse();
        if (blockLine.find("BLOCK ") != 0) {
            std::cerr << "Invalid BLOCK response: " << blockLine << std::endl;
            return false;
        }
        std::istringstream bss(blockLine.substr(6));
        uint32_t idx = 0;
        uint32_t dataSize = 0;
        if (!(bss >> idx >> dataSize)) {
            std::cerr << "Failed to parse BLOCK: " << blockLine << std::endl;
            return false;
        }

        std::vector<char> data(dataSize);
        if (!recvRawBytes(data.data(), dataSize)) {
            std::cerr << "Failed to receive block " << idx << std::endl;
            return false;
        }

        if (idx < totalBlocks) {
            blocks[idx] = std::move(data);
        }
    }

    int normalTimeout = 5000;
    setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, (char*)&normalTimeout, sizeof(normalTimeout));

    // 等待 DELTA_DONE
    std::string done = receiveResponse();
    if (done != "DELTA_DONE") {
        std::cerr << "Expected DELTA_DONE, got: " << done << std::endl;
        return false;
    }

    // 用重建后的块写入文件
    fs::path localFilePath(localPath);
    fs::create_directories(localFilePath.parent_path());
    std::ofstream outFile(localFilePath, std::ios::binary | std::ios::trunc);
    if (!outFile) {
        std::cerr << "Cannot open file for writing: " << localPath << std::endl;
        return false;
    }
    for (const auto& blk : blocks) {
        outFile.write(blk.data(), blk.size());
    }
    outFile.close();

    int percent = (totalBlocks > 0)
        ? static_cast<int>(changedCount * 100 / totalBlocks) : 0;
    std::cout << "Delta download completed: " << serverPath
        << " changed=" << changedCount << "/" << totalBlocks
        << " blocks (" << percent << "%)" << std::endl;
    return true;
}



bool FileSyncClient::sendCommand(const std::string& command) {
    if (!isConnected || clientSocket == INVALID_SOCKET) {
        return false;
    }

    // 发送命令并添加换行符
    std::string cmdWithNewline = command + "\n";
    int result = send(clientSocket, cmdWithNewline.c_str(),
        static_cast<int>(cmdWithNewline.length()), 0);

    if (result == SOCKET_ERROR) {
        std::cerr << "Send command failed: " << WSAGetLastError() << std::endl;
        return false;
    }

    return true;
}

// 从 recvBuffer 读一行，不够则继续 recv
std::string FileSyncClient::receiveResponse() {
    if (!isConnected || clientSocket == INVALID_SOCKET) {
        return "";
    }

    char buf[4096];
    while (recvBuffer.find('\n') == std::string::npos) {
        int n = recv(clientSocket, buf, sizeof(buf), 0);
        if (n == SOCKET_ERROR) {
            int error = WSAGetLastError();
            if (error == WSAETIMEDOUT || error == WSAEWOULDBLOCK) break;
            std::cerr << "Receive failed: " << error << std::endl;
            return "";
        }
        if (n == 0) break;
        recvBuffer.append(buf, n);
    }

    size_t newlinePos = recvBuffer.find('\n');
    if (newlinePos == std::string::npos) {
        // 没有完整行，返回全部并清空
        std::string result = recvBuffer;
        recvBuffer.clear();
        if (!result.empty() && result.back() == '\r') result.pop_back();
        return result;
    }

    std::string line = recvBuffer.substr(0, newlinePos);
    recvBuffer.erase(0, newlinePos + 1);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return line;
}

// 从 recvBuffer 读取 size 字节二进制数据
bool FileSyncClient::recvRawBytes(char* out, uint32_t size) {
    uint32_t received = 0;

    // 先从缓冲区取
    if (!recvBuffer.empty()) {
        uint32_t fromBuf = static_cast<uint32_t>(std::min<size_t>(recvBuffer.size(), size));
        memcpy(out, recvBuffer.data(), fromBuf);
        recvBuffer.erase(0, fromBuf);
        received += fromBuf;
    }

    // 剩余直接 recv
    while (received < size) {
        int n = recv(clientSocket, out + received, static_cast<int>(size - received), 0);
        if (n <= 0) {
            std::cerr << "recvRawBytes failed" << std::endl;
            return false;
        }
        received += n;
    }
    return true;
}

bool FileSyncClient::generateFileManifest() {
    try {
        auto files = generateFileTree(localFolder);
        std::ofstream manifest(localFolder + "/manifest.txt");

        if (!manifest) {
            std::cerr << "Cannot create manifest file" << std::endl;
            return false;
        }

        for (const auto& file : files) {
            // 获取相对路径
            std::string relativePath = fs::relative(file.path, localFolder).string();
            std::replace(relativePath.begin(), relativePath.end(), '\\', '/');

            // 将时间转换为字符串
            auto timeT = std::chrono::system_clock::to_time_t(file.lastModified);
            std::tm tm;
            localtime_s(&tm, &timeT);
            char timeBuffer[64];
            strftime(timeBuffer, sizeof(timeBuffer), "%Y-%m-%d %H:%M:%S", &tm);

            manifest << relativePath << "|"
                << file.size << "|"
                << timeBuffer << "|"
                << file.hash << "\n";
        }

        manifest.close();
        std::cout << "Generated manifest with " << files.size() << " files" << std::endl;
        return true;

    }
    catch (const std::exception& ex) {
        std::cerr << "Error generating manifest: " << ex.what() << std::endl;
        return false;
    }
}

bool FileSyncClient::syncFolder() {
    if (!connectToServer()) {
        return false;
    }

    //std::cout << "Starting synchronization for folder: " << localFolder << std::endl;

    // 生成本地文件清单
    auto localFiles = generateFileTree(localFolder);
    std::cout << "Found " << localFiles.size() << " local files" << std::endl;

    //// 生成清单文件（用于调试）
    //generateFileManifest();

    // 尝试获取远程文件清单
    sendCommand("GET_MANIFEST");
    std::string manifestResponse = receiveResponse(true); 
    if (manifestResponse.empty()) {
        std::cerr << "Failed to receive manifest from server" << std::endl;
        return false;
    }
    std::vector<FileInfo> remoteFiles = parseManifestResponse(manifestResponse);

 
  
    

    std::cout << "Found " << remoteFiles.size() << " remote files" << std::endl;

    // 比较清单并生成同步任务
    auto tasks = compareManifestswithRemote(localFiles, remoteFiles);
    std::cout << "Generated " << tasks.size() << " sync tasks" << std::endl;

    // 执行同步任务
    if (tasks.empty()) {
        std::cout << "No files need synchronization" << std::endl;
        return true;
    }

    bool success = performSync(tasks);

    if (success) {
        std::cout << "Synchronization completed successfully" << std::endl;
    }
    else {
        std::cerr << "Synchronization failed" << std::endl;
    }

    return success;
}

std::vector<SyncTask> FileSyncClient::compareManifestswithRemote(const std::vector<FileInfo>& manifest,
    const std::vector<FileInfo>& remote) {
    std::vector<SyncTask> tasks;

    // 构建清单文件映射
    std::unordered_map<std::string, FileInfo> manifestMap;
    for (const auto& file : manifest) {
        std::string key = file.path;
        std::replace(key.begin(), key.end(), '\\', '/');
        // 跳过清单文件本身
        if (key != "manifest.txt") {
            manifestMap[key] = file;
        }
    }

    // 构建远程文件映射
    std::unordered_map<std::string, FileInfo> remoteMap;
    for (const auto& file : remote) {
        std::string key = file.path;
        std::replace(key.begin(), key.end(), '\\', '/');
        // 跳过清单文件本身
        if (key != "manifest.txt") {
            remoteMap[key] = file;
        }
    }

   

    // 检查需要下载的文件（远程有，清单没有）
    for (const auto& [path, remoteFile] : remoteMap) {
        auto manifestIt = manifestMap.find(path);

        if (manifestIt == manifestMap.end()) {
            // 情况1：远程有，清单没有 → 需要下载
            SyncTask task;
            task.operation = SyncOperation::Download;

            // 构建下载任务信息
            FileInfo downloadInfo;
            downloadInfo.path = (fs::path(localFolder) / path).string();
            downloadInfo.size = remoteFile.size;
            downloadInfo.lastModified = remoteFile.lastModified;
            downloadInfo.hash = remoteFile.hash;

            task.fileInfo = downloadInfo;
            task.serverPath = path;
           
            tasks.push_back(task);

            std::cout << "[NEW] " << path
                << " (" << formatFileSize(remoteFile.size) << ")" << std::endl;
        }
        else {
            // 情况2：清单和远程都有，检查是否需要下载更新
            const FileInfo& manifestFile = manifestIt->second;

            // 检查文件是否被修改
            bool isRemoteModified = false;

            // 如果有哈希值，优先比较哈希（最可靠）
            if (!remoteFile.hash.empty() && !manifestFile.hash.empty()) {
                if (remoteFile.hash != manifestFile.hash) {
                    isRemoteModified = true;
                    std::cout << "[MODIFIED] " << path
                        <<  std::endl;
                }
            }
            // 如果没有哈希值，比较修改时间
            else {
                auto remoteTime = std::chrono::duration_cast<std::chrono::milliseconds>(
                    remoteFile.lastModified.time_since_epoch());
                auto manifestTime = std::chrono::duration_cast<std::chrono::milliseconds>(
                    manifestFile.lastModified.time_since_epoch());

                // 设置一个时间阈值（例如1秒），避免因时间同步问题误判
                const int64_t timeThreshold = 1000; // 1秒

                if (remoteTime > manifestTime + std::chrono::milliseconds(timeThreshold)) {
                    isRemoteModified = true;
                    auto diffMs = (remoteTime - manifestTime).count();
                    std::cout << "[MODIFIED] " << path
                       << std::endl;
                }
                else if (remoteFile.size != manifestFile.size) {
                    // 如果时间相同但大小不同，也可能是修改了
                    isRemoteModified = true;
                    std::cout << "[MODIFIED] " << path
                       << std::endl;
                }
            }

            if (isRemoteModified) {
                // 远程文件已修改，需要下载更新
                SyncTask task;
                task.operation = SyncOperation::Download;

                FileInfo downloadInfo;
                downloadInfo.path = (fs::path(localFolder) / path).string();
                downloadInfo.size = remoteFile.size;
                downloadInfo.lastModified = remoteFile.lastModified;
                downloadInfo.hash = remoteFile.hash;

                task.fileInfo = downloadInfo;
                task.serverPath = path;
              
                tasks.push_back(task);
            }

            // 从manifestMap中移除已匹配的文件
            manifestMap.erase(manifestIt);
        }
    }

    // 现在manifestMap中剩下的都是清单有但远程没有的文件
    for (const auto& [path, manifestFile] : manifestMap) {
        // 情况3：清单有，远程没有 → 文件在服务器上已删除，需要删除本地文件
        SyncTask task;
        task.operation = SyncOperation::DeleteLocal;

        // 需要构建本地文件信息（虽然我们不扫描本地，但需要路径信息）
        FileInfo localFileInfo;
        localFileInfo.path = (fs::path(localFolder) / path).string();
        localFileInfo.size = manifestFile.size;
        localFileInfo.lastModified = manifestFile.lastModified;
        localFileInfo.hash = manifestFile.hash;

        task.fileInfo = localFileInfo;
        task.serverPath = path;
       
        tasks.push_back(task);

        std::cout << "[DELETE] " << path
            << " (removed from server)" << std::endl;
    }

 

    return tasks;
}

bool FileSyncClient::performSync(const std::vector<SyncTask>& tasks) {
    bool overallSuccess = true;
    int successCount = 0;
    int failureCount = 0;
    int uploadCount = 0;
    int downloadCount = 0;
    int deleteLocalCount = 0;
    int deleteServerCount = 0;

    std::cout << "Starting sync with " << tasks.size() << " tasks..." << std::endl;

    // 预先读取manifest文件内容
    std::string manifestPath = localFolder + "/manifest.txt";
    std::vector<FileInfo> manifestFiles = parseManifest(manifestPath);

    // 将manifest内容转换为便于查找和修改的结构
    std::unordered_map<std::string, FileInfo> manifestMap;
    for (const auto& file : manifestFiles) {
        std::string key = file.path;
        std::replace(key.begin(), key.end(), '\\', '/');
        if (key != "manifest.txt") {
            manifestMap[key] = file;
        }
    }

    for (size_t i = 0; i < tasks.size(); ++i) {
        const auto& task = tasks[i];
        bool taskSuccess = false;
        bool manifestUpdated = false;
        FileInfo updatedFileInfo;

        try {
            std::cout << "[" << (i + 1) << "/" << tasks.size() << "] ";

            switch (task.operation) {
            case SyncOperation::Upload:
                std::cout << "Uploading: " << task.serverPath << " ("
                    << formatFileSize(task.fileInfo.size) << ")" << std::endl;
                taskSuccess = sendFile(task.fileInfo.path, task.serverPath,task.fileInfo.lastModified);
                if (taskSuccess) {
                    // 上传成功后，将文件信息添加到manifest
                    updatedFileInfo = task.fileInfo;
                    updatedFileInfo.path = task.serverPath; // 使用服务器路径（相对路径）
                    manifestMap[task.serverPath] = updatedFileInfo;
                    manifestUpdated = true;
                    std::cout << "   Added to manifest: " << task.serverPath << std::endl;
                }
                uploadCount++;
                break;

            case SyncOperation::Download:
                std::cout << "Downloading: " << task.serverPath << " ("
                    << formatFileSize(task.fileInfo.size) << ")" << std::endl;
                 
                taskSuccess = receiveFile(task.serverPath, task.fileInfo.path);
                if (taskSuccess) {
                    // 下载成功后，获取实际文件信息并添加到manifest
                        manifestMap[task.serverPath] = task.fileInfo;
                        manifestUpdated = true;
                        setFileLastModified(task.fileInfo.path,task.fileInfo.lastModified);
                    
                }
                downloadCount++;
                break;

            case SyncOperation::DeleteLocal:
                std::cout << "Deleting local file: " << task.fileInfo.path << std::endl;
                taskSuccess = deleteLocalFile(task.fileInfo.path);
                if (taskSuccess) {
                    // 删除本地文件后，从manifest中移除
                    auto it = manifestMap.find(task.serverPath);
                    if (it != manifestMap.end()) {
                        manifestMap.erase(it);
                        manifestUpdated = true;
                        std::cout << "   Removed from manifest: " << task.serverPath << std::endl;
                    }
                }
                deleteLocalCount++;
                break;

            case SyncOperation::DeleteServer:
                std::cout << "Deleting server file: " << task.serverPath << std::endl;
                taskSuccess = deleteServerFile(task.serverPath);
                if (taskSuccess) {
                    // 删除服务器文件后，从manifest中移除
                    auto it = manifestMap.find(task.serverPath);
                    if (it != manifestMap.end()) {
                        manifestMap.erase(it);
                        manifestUpdated = true;
                        std::cout << "   Removed from manifest: " << task.serverPath << std::endl;
                    }
                }
                deleteServerCount++;
                break;

            default:
                std::cerr << "Unknown operation for: " << task.serverPath << std::endl;
                taskSuccess = false;
                break;
            }

            if (taskSuccess) {
                successCount++;
                std::cout << "   Success" << std::endl;

                // 如果manifest有更新，立即写入文件
                if (manifestUpdated) {
                    writeManifestFile(manifestPath, manifestMap);

                }
            }
            else {
                failureCount++;
                std::cerr << "    Failed" << std::endl;
                overallSuccess = false;

              
             
            }

        }
        catch (const std::exception& ex) {
            std::cerr << "Sync task failed: " << ex.what() << std::endl;
            failureCount++;
            overallSuccess = false;
        }

        // 短暂延迟，避免过度占用资源
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // 最终确保manifest文件被写入（即使没有任务成功，也要写入以保持一致性）
    try {
        writeManifestFile(manifestPath, manifestMap);
    }
    catch (const std::exception& ex) {
        std::cerr << "Warning: Failed to write manifest file: " << ex.what() << std::endl;
    }

    // 输出详细统计信息
    std::cout << "\n==========================================" << std::endl;
    std::cout << "Sync Summary:" << std::endl;
    std::cout << "==========================================" << std::endl;
    std::cout << "Total tasks: " << tasks.size() << std::endl;
    std::cout << "Success: " << successCount << std::endl;
    std::cout << "Failed: " << failureCount << std::endl;
    std::cout << "------------------------------------------" << std::endl;
    std::cout << "Uploads:   " << uploadCount << std::endl;
    std::cout << "Downloads: " << downloadCount << std::endl;
    std::cout << "Delete local:  " << deleteLocalCount << std::endl;
    std::cout << "Delete server: " << deleteServerCount << std::endl;
    std::cout << "Manifest entries: " << manifestMap.size() << std::endl;
    std::cout << "==========================================" << std::endl;

    return overallSuccess;
}

void FileSyncClient::startAutoSync(int intervalSeconds) {
    if (stopRequested) {
        stopRequested = false;
    }

    if (syncThread.joinable()) {
        syncThread.join();
    }

    syncThread = std::thread([this, intervalSeconds]() {
        int cycle = 0;
        while (!stopRequested) {
            cycle++;
            std::cout << "\n=== Auto-sync cycle " << cycle << " ===" << std::endl;

            try {
                std::lock_guard<std::mutex> lock(syncMutex);
                if (!syncFolder()) {
                    std::cerr << "Auto-sync cycle " << cycle << " failed" << std::endl;
                }
                else {
                    std::cout << "Auto-sync cycle " << cycle << " completed" << std::endl;
                }
            }
            catch (const std::exception& ex) {
                std::cerr << "Error in auto-sync cycle " << cycle << ": " << ex.what() << std::endl;
            }

            // 等待下一个周期，但允许提前停止
            for (int i = 0; i < intervalSeconds && !stopRequested; ++i) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
        }
        std::cout << "Auto-sync stopped" << std::endl;
        });
}

void FileSyncClient::stopAutoSync() {
    stopRequested = true;
    if (syncThread.joinable()) {
        syncThread.join();
    }
}

bool FileSyncClient::verifyFileIntegrity(const std::string& filePath, const std::string& expectedHash) {
    std::string actualHash = calculateFileHash(filePath);
    return actualHash == expectedHash;
}

uint64_t FileSyncClient::getFileSize(const std::string& filePath) {
    try {
        return fs::file_size(filePath);
    }
    catch (...) {
        return 0;
    }
}
std::string FileSyncClient::receiveResponse(bool waitForManifestEnd) {
    if (!isConnected || clientSocket == INVALID_SOCKET) {
        return "";
    }

    if (!waitForManifestEnd) {
        return receiveResponse();
    }

    // manifest 模式：设置更长超时，持续接收直到 MANIFEST_END
    int originalTimeout = 0;
    int len = sizeof(originalTimeout);
    getsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, (char*)&originalTimeout, &len);
    int timeout = 30000;
    setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout));

    std::string response;
    char buf[4096];

    auto restore = [&]() {
        setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, (char*)&originalTimeout, sizeof(originalTimeout));
    };

    // 先把 recvBuffer 里已有的数据放入 response
    response = recvBuffer;
    recvBuffer.clear();

    while (true) {
        // 检查是否已有 MANIFEST_END
        size_t endPos = response.find("MANIFEST_END");
        if (endPos != std::string::npos) {
            size_t afterEnd = endPos + 12;
            if (afterEnd >= response.size() || response[afterEnd] == '\n' || response[afterEnd] == '\r') {
                // 把 MANIFEST_END 之后的数据存回 recvBuffer
                size_t nextLine = response.find('\n', endPos);
                if (nextLine != std::string::npos)
                    recvBuffer = response.substr(nextLine + 1);
                break;
            }
        }

        if (response.size() > 10 * 1024 * 1024) {
            std::cerr << "Warning: manifest response too large" << std::endl;
            break;
        }

        int n = recv(clientSocket, buf, sizeof(buf), 0);
        if (n == SOCKET_ERROR) {
            int error = WSAGetLastError();
            if (error == WSAETIMEDOUT) {
                std::cerr << "Receive timeout occurred" << std::endl;
                break;
            }
            std::cerr << "Receive failed: " << error << std::endl;
            break;
        }
        if (n == 0) {
            std::cerr << "Connection closed by server" << std::endl;
            break;
        }
        response.append(buf, n);
    }

    restore();
    return response;
}

std::vector<FileInfo> FileSyncClient::parseManifestResponse(const std::string& manifestData) {
    std::vector<FileInfo> remoteFiles;

    if (manifestData.empty()) {
        std::cerr << "Empty manifest data received" << std::endl;
        return remoteFiles;
    }

    std::istringstream dataStream(manifestData);
    std::string line;
    int fileCount = 0;
    bool manifestStarted = false;

    

    while (std::getline(dataStream, line)) {
        // 移除回车符（如果有）
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        // 跳过空行
        if (line.empty()) {
            continue;
        }

        // 检查清单开始标记
        if (line == "MANIFEST_START") {
            manifestStarted = true;
          
            continue;
        }

        // 检查清单结束标记
        if (line == "MANIFEST_END") {
         
            break;
        }

        // 如果没有MANIFEST_START标记，但已经有数据，也尝试解析
        if (!manifestStarted && line.find('|') != std::string::npos) {
            manifestStarted = true;
        }

        // 解析文件行：格式为 "路径|大小|时间字符串|哈希"
        if (manifestStarted && line.find('|') != std::string::npos) {
            size_t pipe1 = line.find('|');
            size_t pipe2 = line.find('|', pipe1 + 1);
            size_t pipe3 = line.find('|', pipe2 + 1);

            if (pipe1 != std::string::npos && pipe2 != std::string::npos && pipe3 != std::string::npos) {
                try {
                    FileInfo info;

                    // 提取路径（相对路径）
                    info.path = line.substr(0, pipe1);

                    // 提取文件大小
                    std::string sizeStr = line.substr(pipe1 + 1, pipe2 - pipe1 - 1);
                    info.size = std::stoull(sizeStr);

                    // 提取修改时间字符串
                    std::string timeStr = line.substr(pipe2 + 1, pipe3 - pipe2 - 1);

                    // 解析时间字符串
                    std::tm tm = {};
                    std::istringstream timeStream(timeStr);

                    // 尝试解析时间，支持多种格式
                    bool timeParsed = false;

                    // 尝试标准格式: YYYY-MM-DD HH:MM:SS
                    if (timeStr.find('-') != std::string::npos && timeStr.find(':') != std::string::npos) {
                        // 尝试完整格式
                        timeStream >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
                        if (!timeStream.fail()) {
                            timeParsed = true;
                        }
                        else {
                            // 尝试服务器可能使用的错误格式
                            timeStream.clear();
                            timeStream.str(timeStr);
                            timeStream >> std::get_time(&tm, "%Y-%m-d %H:%M:%S");
                            if (!timeStream.fail()) {
                                timeParsed = true;
                            }
                        }
                    }

                    if (timeParsed) {
                      
                        time_t timeValue = std::mktime(&tm);  // 将本地时间转换为 UTC 时间戳
                        info.lastModified = std::chrono::system_clock::from_time_t(timeValue)+ std::chrono::hours(8);
                    }
                    else {
                        std::cerr << "Warning: Failed to parse time string: '" << timeStr
                            << "' for file: " << info.path << std::endl;

                        // 如果解析失败，尝试作为时间戳处理
                        try {
                            long long timestamp = std::stoll(timeStr);
                            info.lastModified = std::chrono::system_clock::from_time_t(timestamp);
                        }
                        catch (...) {
                            // 最后使用当前时间
                            info.lastModified = std::chrono::system_clock::now();
                        }
                    }

                    // 提取哈希值
                    info.hash = line.substr(pipe3 + 1);

                    remoteFiles.push_back(info);
                    fileCount++;

                    // 每处理50个文件显示一次进度
                    if (fileCount % 50 == 0) {
                     
                    }

                }
                catch (const std::exception& e) {
                    std::cerr << "Error parsing manifest line '" << line
                        << "': " << e.what() << std::endl;
                }
            }
            else {
                std::cerr << "Invalid manifest line format (not enough '|'): " << line << std::endl;
            }
        }
        else if (manifestStarted) {
            // 如果不是文件行，可能是其他命令，记录但不处理
            if (line.find("ERROR") == 0 || line.find("WARNING") == 0) {
                std::cerr << "Server message in manifest: " << line << std::endl;
            }
        }
    }

  

    // 验证解析结果
    if (!manifestStarted && remoteFiles.empty()) {
        std::cerr << "Warning: No valid manifest data found in response" << std::endl;
    }

    return remoteFiles;
}

std::vector<FileInfo> FileSyncClient::parseManifest(const std::string& manifestPath) {
    std::vector<FileInfo> manifestFiles;

    if (!fileExists(manifestPath)) {
        std::cout << "Manifest file not found: " << manifestPath << std::endl;
        return manifestFiles;
    }

    std::ifstream manifestFile(manifestPath);
    if (!manifestFile.is_open()) {
        std::cerr << "Cannot open manifest file: " << manifestPath << std::endl;
        return manifestFiles;
    }

    std::string line;
    int lineNumber = 0;

    while (std::getline(manifestFile, line)) {
        lineNumber++;

        // 跳过空行
        if (line.empty()) {
            continue;
        }

        try {
            // 按'|'分割字段：路径|大小|修改时间|哈希
            std::istringstream iss(line);
            std::string token;
            std::vector<std::string> tokens;

            while (std::getline(iss, token, '|')) {
                tokens.push_back(token);
            }

            if (tokens.size() < 3) { // 至少需要路径、大小、修改时间
                std::cerr << "Warning: Invalid manifest entry at line "
                    << lineNumber << ": " << line << std::endl;
                continue;
            }

            FileInfo info;
            info.path = tokens[0]; // 相对路径
            info.size = std::stoull(tokens[1]);

            // 解析时间字符串
            std::tm tm = {};
            std::istringstream timeStream(tokens[2]);
            timeStream >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
            if (timeStream.fail()) {
                // 尝试其他格式
                timeStream.clear();
                timeStream.str(tokens[2]);
                timeStream >> std::get_time(&tm, "%Y/%m/%d %H:%M:%S");
            }

            if (!timeStream.fail()) {
                auto timeT = _mkgmtime(&tm);
                info.lastModified = std::chrono::system_clock::from_time_t(timeT);
            }
            else {
                std::cerr << "Warning: Cannot parse time at line "
                    << lineNumber << ": " << tokens[2] << std::endl;
                // 使用当前时间作为默认值
                info.lastModified = std::chrono::system_clock::now();
            }

            // 如果有哈希值
            if (tokens.size() > 3) {
                info.hash = tokens[3];
            }

            manifestFiles.push_back(info);
        }
        catch (const std::exception& e) {
            std::cerr << "Error parsing manifest line " << lineNumber
                << ": " << e.what() << std::endl;
        }
    }

    manifestFile.close();
    

    return manifestFiles;
}


std::vector<SyncTask> FileSyncClient::compareWithManifest(
    const std::vector<FileInfo>& local,
    const std::vector<FileInfo>& manifest) {

    std::vector<SyncTask> tasks;

    // 使用map来快速查找，key为相对路径
    std::unordered_map<std::string, FileInfo> localMap;
    std::unordered_map<std::string, FileInfo> manifestMap;

    // 构建本地文件映射
    for (const auto& file : local) {
        try {
            // 跳过清单文件本身，不要同步它
            std::string relativePath = fs::relative(file.path, localFolder).string();
            std::replace(relativePath.begin(), relativePath.end(), '\\', '/');

            // 跳过manifest.txt文件，不参与同步比较
            if (relativePath == "manifest.txt") {
                continue;
            }

            localMap[relativePath] = file;
        }
        catch (const std::exception& e) {
            std::cerr << "Error processing local file path: " << e.what() << std::endl;
            continue;
        }
    }

    // 构建清单文件映射
    for (const auto& file : manifest) {
        try {
            // 清单中的路径应该已经是相对路径
            std::string relativePath = file.path;
            std::replace(relativePath.begin(), relativePath.end(), '\\', '/');

            // 跳过清单文件本身
            if (relativePath == "manifest.txt") {
                continue;
            }

            manifestMap[relativePath] = file;
        }
        catch (const std::exception& e) {
            std::cerr << "Error processing manifest file path: " << e.what() << std::endl;
            continue;
        }
    }

    // 第一步：比较本地文件和清单文件，找出需要同步的文件
    for (const auto& [relativePath, localFile] : localMap) {
        auto manifestIt = manifestMap.find(relativePath);

        if (manifestIt == manifestMap.end()) {
            // 情况1：本地有，清单上没有 -> 新文件，需要上传/添加到清单
            SyncTask task;
            task.operation = SyncOperation::Upload;
            task.fileInfo = localFile;
            task.serverPath = relativePath;
        
            tasks.push_back(task);
            std::cout << "[NEW] " << relativePath << std::endl;
        }
        else {
            // 情况2：本地和清单上都有，比较修改时间和哈希
            const FileInfo& manifestFile = manifestIt->second;

            // 检查文件是否被修改（比较修改时间或哈希值）
            bool isModified = false;

            // 方式1：比较修改时间（毫秒级精度）
            auto localTime = std::chrono::duration_cast<std::chrono::milliseconds>(
                localFile.lastModified.time_since_epoch());
            auto manifestTime = std::chrono::duration_cast<std::chrono::milliseconds>(
                manifestFile.lastModified.time_since_epoch());
            auto diff = localTime - manifestTime;
            if (abs(diff.count())>1000) {
                isModified = true;
                std::cout << "[MODIFIED] " << relativePath << std::endl;
                   
            }
            // 方式2：比较文件哈希（更可靠，但计算成本高）
            else if (!localFile.hash.empty() && !manifestFile.hash.empty()
                && localFile.hash != manifestFile.hash) {
                isModified = true;
              std::cout << "[MODIFIED] " << relativePath << std::endl;
            }
            // 方式3：比较文件大小（快速检查）
            else if (localFile.size != manifestFile.size) {
                isModified = true;
                std::cout << "[MODIFIED] " << relativePath << std::endl;
                  
            }

            if (isModified) {
                // 文件被修改，需要更新
                SyncTask task;
                task.operation = SyncOperation::Upload;
                task.fileInfo = localFile;
                task.serverPath = relativePath;
 
                tasks.push_back(task);
            }

            // 从manifestMap中移除已匹配的文件
            manifestMap.erase(manifestIt);
        }
    }

    // 第二步：处理清单中有但本地没有的文件
    for (const auto& [relativePath, manifestFile] : manifestMap) {
        // 情况3：清单上有，本地没有 -> 文件被删除
        SyncTask task;
        task.operation = SyncOperation::DeleteServer;
        task.fileInfo = manifestFile;
        task.serverPath = relativePath;

        tasks.push_back(task);
        std::cout << "[DELETED] " << relativePath << std::endl;
    }

  

    return tasks;
}

bool FileSyncClient::deleteLocalFile(const std::string& localPath) {
    try {
        // 检查文件是否存在
        if (!fileExists(localPath)) {
            std::cout << "  Local file does not exist, already deleted: " << localPath << std::endl;
            return true; // 文件已不存在，视为删除成功
        }

        // 如果是目录，需要递归删除
        if (fs::is_directory(localPath)) {
            std::error_code ec;
            uintmax_t count = fs::remove_all(localPath, ec);
            if (!ec) {
                std::cout << "  Deleted directory with " << count << " items: " << localPath << std::endl;
                return true;
            }
            else {
                std::cerr << "  Failed to delete directory: " << ec.message() << std::endl;
                return false;
            }
        }
        else {
            // 删除普通文件
            bool result = fs::remove(localPath);
            if (result) {
                std::cout << "  Deleted local file: " << localPath << std::endl;

                // 尝试删除可能存在的空父目录
                try {
                    fs::path parent = fs::path(localPath).parent_path();
                    while (!parent.empty() && fs::exists(parent) && fs::is_empty(parent)) {
                        fs::remove(parent);
                        parent = parent.parent_path();
                    }
                }
                catch (...) {
                    // 忽略删除空目录时的错误
                }

                return true;
            }
            else {
                std::cerr << "  Failed to delete local file: " << localPath << std::endl;
                return false;
            }
        }
    }
    catch (const std::exception& ex) {
        std::cerr << "  Error deleting local file: " << ex.what() << std::endl;
        return false;
    }
}

bool FileSyncClient::deleteServerFile(const std::string& serverPath) {
    try {
        // 发送删除命令给服务器
        std::string command = "DELETE " + serverPath;
        if (!sendCommand(command)) {
            std::cerr << "  Failed to send DELETE command" << std::endl;
            return false;
        }

        // 等待服务器响应
        std::string response = receiveResponse();
        std::cout << "  Server response: " << response << std::endl;

        return response.find("SUCCESS File deleted") == 0;
    }
    catch (const std::exception& ex) {
        std::cerr << "  Error deleting server file: " << ex.what() << std::endl;
        return false;
    }
}

std::string FileSyncClient::formatFileSize(uint64_t size) {
    const char* units[] = { "B", "KB", "MB", "GB", "TB" };
    int unitIndex = 0;
    double displaySize = static_cast<double>(size);

    while (displaySize >= 1024.0 && unitIndex < 4) {
        displaySize /= 1024.0;
        unitIndex++;
    }

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2) << displaySize << " " << units[unitIndex];
    return oss.str();
}




bool FileSyncClient::Check_status() {
    if (!connectToServer()) {
        return false;
    }

  

    // 生成本地文件清单
    std::cout << "*************************************************************************************************" << std::endl;
	std::cout << "LOCAL FOLDER STATUS:" << std::endl;

    std::vector<FileInfo>Manifest = parseManifest(localFolder + "/manifest.txt");

    std::vector<FileInfo>Filetree = generateFileTree(localFolder);
   
    std::cout << std::endl;
   auto  tasks1=compareWithManifest(Filetree, Manifest);
   if (tasks1.size() > 0)
       std::cout << tasks1.size() << " Changes Detected in Local Folder" << std::endl;
   else
       std::cout << "Local is No Changed"<<std::endl;
    std::cout << "*************************************************************************************************" << std::endl;
    std::cout << "REMOTE FOLDER STATUS : " << std::endl;
    std::cout << std::endl;
    sendCommand("GET_MANIFEST");
    std::string manifestResponse = receiveResponse(true);
    if (manifestResponse.empty()) {
        std::cerr << "Failed to get Remote Status" << std::endl;
        std::cout << "*************************************************************************************************" << std::endl;
        return false;
    }
    std::vector<FileInfo> remoteFiles = parseManifestResponse(manifestResponse);

    auto tasks2=compareManifestswithRemote(Manifest,remoteFiles);
    if (tasks2.size() > 0)
        std::cout << tasks2.size() << " Changes Detected in Remote Folder" << std::endl;
    else
        std::cout << "Remote is No Changed" << std::endl;
    std::cout << "*************************************************************************************************" << std::endl;
    return true;
}


std::vector<SyncTask> FileSyncClient::excludeCommonServerPaths(
    const std::vector<SyncTask>& tasks1,
    const std::vector<SyncTask>& tasks2) {

    std::vector<SyncTask> result;

    // 如果两个队列都为空，直接返回空结果
    if (tasks1.empty()) {
        return result;
    }

    // 如果第二个队列为空，直接返回第一个队列的副本
    if (tasks2.empty()) {
        result = tasks1;
        return result;
    }

    // 首先收集tasks2中所有的serverPath
    std::unordered_set<std::string> tasks2Paths;
    for (const auto& task : tasks2) {
        tasks2Paths.insert(task.serverPath);
    }

    // 遍历tasks1，只添加serverPath不在tasks2中的任务
    for (const auto& task : tasks1) {
        if (tasks2Paths.find(task.serverPath) == tasks2Paths.end()) {
            result.push_back(task);
        }
        else {
            // 可选：输出调试信息
            // std::cout << "Excluding task with serverPath: " << task.serverPath 
            //          << " (operation: " << static_cast<int>(task.operation) << ")" << std::endl;
        }
    }

    return result;
}



bool FileSyncClient::push() {
    if (!connectToServer()) {
        return false;
    }



    // 生成本地文件清单
    std::cout << "local folderc change" << std::endl;

    std::vector<FileInfo>Manifest = parseManifest(localFolder + "/manifest.txt");

    std::vector<FileInfo>Filetree = generateFileTree(localFolder);

    auto tasks1=compareWithManifest(Filetree, Manifest);

    sendCommand("GET_MANIFEST");
    std::string manifestResponse = receiveResponse(true);
    if (manifestResponse.empty()) {
        std::cerr << "Failed to receive manifest from server" << std::endl;
        return false;
    }
    std::vector<FileInfo> remoteFiles = parseManifestResponse(manifestResponse);

   auto tasks2= compareManifestswithRemote(Manifest, remoteFiles);

   auto tasks = excludeCommonServerPaths(tasks1, tasks2);

   bool success = performSync(tasks);

   if (success) {
       std::cout << "Synchronization completed successfully" << std::endl;
   }
   else {
       std::cerr << "Synchronization failed" << std::endl;
   }

    return success;
}


bool FileSyncClient::pull() {
    if (!connectToServer()) {
        return false;
    }



    // 生成本地文件清单
    std::cout << "local folderc change" << std::endl;

    std::vector<FileInfo>Manifest = parseManifest(localFolder + "/manifest.txt");

    std::vector<FileInfo>Filetree = generateFileTree(localFolder);

    auto tasks1 = compareWithManifest(Filetree, Manifest);

    sendCommand("GET_MANIFEST");
    std::string manifestResponse = receiveResponse(true);
    if (manifestResponse.empty()) {
        std::cerr << "Failed to receive manifest from server" << std::endl;
        return false;
    }
    
    std::vector<FileInfo> remoteFiles = parseManifestResponse(manifestResponse);

    auto tasks2 = compareManifestswithRemote(Manifest, remoteFiles);

    auto tasks = excludeCommonServerPaths(tasks2, tasks1);

    bool success = performSync(tasks);

    if (success) {
        std::cout << "Synchronization completed successfully" << std::endl;
    }
    else {
        std::cerr << "Synchronization failed" << std::endl;
    }

    return success;
}



bool FileSyncClient::writeManifestFile(
    const std::string& manifestPath,
    const std::unordered_map<std::string, FileInfo>& manifestMap) {

    try {
        std::ofstream manifestFile(manifestPath);
        if (!manifestFile.is_open()) {
            std::cerr << "Cannot open manifest file for writing: " << manifestPath << std::endl;
            return false;
        }

        // 按照路径排序输出，便于阅读
        std::vector<std::string> sortedPaths;
        for (const auto& [path, _] : manifestMap) {
            sortedPaths.push_back(path);
        }
        std::sort(sortedPaths.begin(), sortedPaths.end());

        for (const auto& path : sortedPaths) {
            const FileInfo& info = manifestMap.at(path);

            // 将时间转换为字符串
          

           std::string timeBuffer=formatTimePoint(info.lastModified);

            // 写入格式：路径|大小|修改时间|哈希
            manifestFile << path << "|"
                << info.size << "|"
                << timeBuffer << "|"
                << info.hash << "\n";
        }

        manifestFile.close();
        return true;
    }
    catch (const std::exception& ex) {
        std::cerr << "Error writing manifest file: " << ex.what() << std::endl;
        return false;
    }
}


FileInfo FileSyncClient::getFileInfo(const std::string& filePath) {
    FileInfo info;
    info.path = filePath;

    try {
        if (fs::exists(filePath) && fs::is_regular_file(filePath)) {
            info.size = fs::file_size(filePath);

            // 获取文件修改时间
            auto ft = fs::last_write_time(filePath);
            info.lastModified = fileTimeToSystemClock(ft);

            // 计算文件哈希（可选，可以注释掉以提高性能）
            info.hash = calculateFileHash(filePath);
        }
    }
    catch (const std::exception& ex) {
        throw std::runtime_error("Cannot get file info for " + filePath + ": " + ex.what());
    }

    return info;
}


std::string FileSyncClient::formatTimePoint(const std::chrono::system_clock::time_point& tp) {
    std::time_t timeT = std::chrono::system_clock::to_time_t(tp);
    std::tm tm;

    if (gmtime_s(&tm, &timeT) != 0) {
        return "时间转换错误";
    }

    std::ostringstream oss;

    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}


fs::file_time_type FileSyncClient::systemClockToFileTime(const std::chrono::system_clock::time_point& sys_tp_utc8) {
    using namespace std::chrono;

    // 1. 你的 sys_tp_utc8 实际上是 UTC-8，先转回 UTC
    auto utc_time = sys_tp_utc8 - hours(8);

    // 2. 转换到文件系统时间
    auto ft = fs::file_time_type::clock::now() +
        (utc_time - system_clock::now());

    return ft;
}

bool FileSyncClient:: setFileLastModified(const std::string& filePath,
    const std::chrono::system_clock::time_point& lastModifiedUtc8) {
    try {
        // 将你的 UTC-8 时间转换为文件系统时间
        auto fileTime = systemClockToFileTime(lastModifiedUtc8);

        // 更新文件的最后修改时间
        fs::last_write_time(filePath, fileTime);
        return true;
    }
    catch (const std::exception& ex) {
        std::cerr << "Error setting file modification time for "
            << filePath << ": " << ex.what() << std::endl;
        return false;
    }
}