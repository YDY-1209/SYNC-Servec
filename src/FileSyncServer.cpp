#include "FileSyncServer.h"
#include <iostream>
#include <sstream>
#include <iomanip>
#include <algorithm>

// 防止Windows的min/max宏与std::min/std::max冲突
#ifndef NOMINMAX
#define NOMINMAX
#endif

// 全局Winsock初始化标志
static bool winsockInitialized = false;

// 改为extern声明，表示变量在其他文件中定义
extern FileSyncServer* g_server;

// 辅助函数：将文件系统时间转换为系统时钟时间（C++17兼容）
std::chrono::system_clock::time_point FileSyncServer::fileTimeToSystemClock(const fs::file_time_type& ft) {
    // 兼容 C++17/VS 的文件时间到系统时间转换
    using namespace std::chrono;
    auto sctp = time_point_cast<system_clock::duration>(ft - fs::file_time_type::clock::now()
        + system_clock::now());
    // 2. 从UTC调整到UTC-8（中国时间）
    auto sys_time_utc8 = sctp + hours(8);
    return sys_time_utc8;
}
FileSyncServer::FileSyncServer(int port, const std::string& baseDir)
    : serverPort(port), baseDirectory(baseDir),
    listenSocket(INVALID_SOCKET), isRunning(false) {

    // 确保基础目录存在
    fs::create_directories(baseDirectory);

    // 初始化Winsock（只执行一次）
    if (!winsockInitialized) {
        WSADATA wsaData;
        if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
            std::cerr << "WSAStartup failed: " << WSAGetLastError() << std::endl;
            return;
        }
        winsockInitialized = true;
    }
}

FileSyncServer::~FileSyncServer() {
    stop();

    // 清理所有客户端连接
    {
        std::lock_guard<std::mutex> lock(clientsMutex);
        for (auto& client : clients) {
            if (client->active) {
                client->active = false;
                closesocket(client->socket);
                if (client->thread.joinable()) {
                    client->thread.join();
                }
            }
        }
        clients.clear();
    }
}

bool FileSyncServer::start() {
    if (isRunning) {
        std::cout << "Server is already running" << std::endl;
        return true;
    }

    // 创建监听socket
    listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSocket == INVALID_SOCKET) {
        std::cerr << "Socket creation failed: " << WSAGetLastError() << std::endl;
        return false;
    }

    // 设置socket选项（允许地址重用）
    int reuseAddr = 1;
    if (setsockopt(listenSocket, SOL_SOCKET, SO_REUSEADDR,
        (char*)&reuseAddr, sizeof(reuseAddr)) == SOCKET_ERROR) {
        std::cerr << "Set socket option failed: " << WSAGetLastError() << std::endl;
        closesocket(listenSocket);
        return false;
    }

    // 设置服务器地址
    sockaddr_in serverAddr;
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_addr.s_addr = htonl(INADDR_ANY);  // 监听所有接口
    serverAddr.sin_port = htons(serverPort);

    // 绑定地址
    if (bind(listenSocket, (sockaddr*)&serverAddr, sizeof(serverAddr)) == SOCKET_ERROR) {
        std::cerr << "Bind failed: " << WSAGetLastError() << std::endl;
        closesocket(listenSocket);
        return false;
    }

    // 开始监听
    if (listen(listenSocket, SOMAXCONN) == SOCKET_ERROR) {
        std::cerr << "Listen failed: " << WSAGetLastError() << std::endl;
        closesocket(listenSocket);
        return false;
    }

    // 加载文件清单
    updateFileManifest();

    // 启动服务器
    isRunning = true;

    // 启动接受连接线程
    acceptThread = std::thread(&FileSyncServer::acceptConnections, this);

    std::cout << "File Sync Server started on port " << serverPort << std::endl;
    std::cout << "Base directory: " << baseDirectory << std::endl;
    std::cout << "Server is ready to accept connections..." << std::endl;

    return true;
}

void FileSyncServer::stop() {
    if (!isRunning) {
        return;
    }

    std::cout << "Stopping server..." << std::endl;
    isRunning = false;

    // 关闭监听socket以中断accept调用
    if (listenSocket != INVALID_SOCKET) {
        closesocket(listenSocket);
        listenSocket = INVALID_SOCKET;
    }

    // 等待接受线程结束
    if (acceptThread.joinable()) {
        acceptThread.join();
    }

    
   

    std::cout << "Server stopped" << std::endl;
}

void FileSyncServer::acceptConnections() {
    while (isRunning) {
        sockaddr_in clientAddr;
        int clientAddrSize = sizeof(clientAddr);

        // 接受客户端连接（非阻塞模式）
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(listenSocket, &readSet);

        timeval timeout;
        timeout.tv_sec = 1;
        timeout.tv_usec = 0;

        int selectResult = select(0, &readSet, nullptr, nullptr, &timeout);

        if (selectResult == SOCKET_ERROR) {
            if (!isRunning) break;
            std::cerr << "Select failed: " << WSAGetLastError() << std::endl;
            continue;
        }

        if (selectResult == 0) {
            // 超时，继续循环
            continue;
        }

        if (FD_ISSET(listenSocket, &readSet)) {
            SOCKET clientSocket = accept(listenSocket, (sockaddr*)&clientAddr, &clientAddrSize);

            if (clientSocket == INVALID_SOCKET) {
                if (!isRunning) break;
                std::cerr << "Accept failed: " << WSAGetLastError() << std::endl;
                continue;
            }

            // 获取客户端IP地址
            char clientIP[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &clientAddr.sin_addr, clientIP, INET_ADDRSTRLEN);
            int clientPort = ntohs(clientAddr.sin_port);

            std::cout << "New client connected: " << clientIP << ":" << clientPort << std::endl;

            // 创建客户端连接对象
            auto client = std::make_unique<ClientConnection>();
            client->socket = clientSocket;
            client->address = clientAddr;
            client->active = true;

            // 添加到客户端列表
            {
                std::lock_guard<std::mutex> lock(clientsMutex);
                clients.push_back(std::move(client));
            }
            // 启动客户端处理线程（在push_back后，用原始指针访问）
            clients.back()->thread = std::thread(&FileSyncServer::handleClient, this, clients.back().get());
        }
    }
}

void FileSyncServer::handleClient(ClientConnection* client) {
    SOCKET clientSocket = client->socket;

    // 设置接收超时（1000秒）
    int timeout = 1000000;
    setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout));

    try {
        while (client->active && isRunning) {
            // 接收客户端命令
            std::string command = receiveCommand(clientSocket);

            if (command.empty()) {
                // 连接关闭或超时
                break;
            }
          std::cout<<command;
            // 处理命令
          processCommand(clientSocket, command);

            // 检查是否需要断开连接
            if (command.find("QUIT") == 0) {
                break;
            }
        }
    }
    catch (const std::exception& ex) {
        std::cerr << "Error handling client: " << ex.what() << std::endl;
    }

    // 关闭客户端连接
    /*cleanupClient(client);*/
}

std::string FileSyncServer::receiveCommand(SOCKET clientSocket) {
    std::string& buf = recvBuffers[clientSocket];
    char buffer[4096];

    while (true) {
        // 先检查缓冲区里是否已有完整一行
        size_t newlinePos = buf.find('\n');
        if (newlinePos != std::string::npos) {
            std::string command = buf.substr(0, newlinePos);
            buf.erase(0, newlinePos + 1); // 保留多读的数据
            command.erase(std::remove(command.begin(), command.end(), '\r'), command.end());
            return command;
        }

        int bytesReceived = recv(clientSocket, buffer, sizeof(buffer), 0);
        if (bytesReceived == SOCKET_ERROR) {
            int error = WSAGetLastError();
            if (error == WSAETIMEDOUT || error == WSAEWOULDBLOCK) {
                return "";
            }
            std::cerr << "Receive failed: " << error << std::endl;
            return "";
        }
        if (bytesReceived == 0) {
            return "";
        }
        buf.append(buffer, bytesReceived);
    }
}

bool FileSyncServer::receiveRawBytes(SOCKET clientSocket, char* out, uint32_t size) {
    std::string& buf = recvBuffers[clientSocket];
    uint32_t received = 0;

    // 先从缓冲区取
    if (!buf.empty()) {
        uint32_t fromBuf = static_cast<uint32_t>(std::min<size_t>(buf.size(), size));
        memcpy(out, buf.data(), fromBuf);
        buf.erase(0, fromBuf);
        received += fromBuf;
    }

    // 剩余的直接 recv
    while (received < size) {
        int n = recv(clientSocket, out + received, static_cast<int>(size - received), 0);
        if (n <= 0) {
            std::cerr << "receiveRawBytes failed" << std::endl;
            return false;
        }
        received += n;
    }
    return true;
}

bool FileSyncServer::sendResponse(SOCKET clientSocket, const std::string& response) {
    std::string responseWithNewline = response + "\n";
    int result = send(clientSocket, responseWithNewline.c_str(),
        static_cast<int>(responseWithNewline.length()), 0);

    if (result == SOCKET_ERROR) {
        std::cerr << "Send response failed: " << WSAGetLastError() << std::endl;
        return false;
    }

    return true;
}

void FileSyncServer::processCommand(SOCKET clientSocket, const std::string& command) {
    std::cout << "Processing command: " << command << std::endl;

    // 解析命令
    std::istringstream iss(command);
    std::string cmd;
    iss >> cmd;
    updateFileManifest();

    if (cmd == "UPLOAD") {
        // 协议格式: UPLOAD <fileSize> <date> <time> <filePath（可含空格）>
        uint64_t fileSize;
        std::string date, time, filePath;
        if (iss >> fileSize >> date >> time) {
            std::getline(iss, filePath);
            // 去掉路径前的一个空格分隔符
            if (!filePath.empty() && filePath.front() == ' ') filePath.erase(0, 1);
            if (!filePath.empty()) {
                std::string lastModifiy_string = date + " " + time;
                handleUpload(clientSocket, filePath, fileSize, lastModifiy_string);
            }
            else {
                sendResponse(clientSocket, "ERROR Invalid upload command format");
            }
        }
        else {
            sendResponse(clientSocket, "ERROR Invalid upload command format");
        }
    }
    else if (cmd == "DOWNLOAD") {
        // 协议格式: DOWNLOAD <filePath（可含空格）>
        std::string filePath;
        if (std::getline(iss, filePath)) {
            if (!filePath.empty() && filePath.front() == ' ') filePath.erase(0, 1);
            if (!filePath.empty()) {
                handleDownload(clientSocket, filePath);
            }
            else {
                sendResponse(clientSocket, "ERROR Invalid download command format");
            }
        }
        else {
            sendResponse(clientSocket, "ERROR Invalid download command format");
        }
    }
    else if (cmd == "GET_MANIFEST") {
        handleGetManifest(clientSocket);
    }
    else if (cmd == "DELETE") {
        // 协议格式: DELETE <filePath（可含空格）>
        std::string filePath;
        if (std::getline(iss, filePath)) {
            if (!filePath.empty() && filePath.front() == ' ') filePath.erase(0, 1);
            if (!filePath.empty()) {
                handleDelete(clientSocket, filePath);
            }
            else {
                sendResponse(clientSocket, "ERROR Invalid delete command format");
            }
        }
        else {
            sendResponse(clientSocket, "ERROR Invalid delete command format");
        }
    }
    else if (cmd == "RESUME_UPLOAD") {
        // 协议格式: RESUME_UPLOAD <totalSize> <date> <time> <filePath（可含空格）>
        uint64_t totalSize;
        std::string date, time, filePath;
        if (iss >> totalSize >> date >> time) {
            std::getline(iss, filePath);
            if (!filePath.empty() && filePath.front() == ' ') filePath.erase(0, 1);
            if (!filePath.empty()) {
                std::string lastModified = date + " " + time;
                handleResumeUpload(clientSocket, filePath, totalSize, lastModified);
            }
            else {
                sendResponse(clientSocket, "ERROR Invalid resume_upload command format");
            }
        }
        else {
            sendResponse(clientSocket, "ERROR Invalid resume_upload command format");
        }
    }
    else if (cmd == "DELTA_UPLOAD") {
        // 协议格式: DELTA_UPLOAD <totalSize> <date> <time> <filePath（可含空格）>
        uint64_t totalSize;
        std::string date, time, filePath;
        if (iss >> totalSize >> date >> time) {
            std::getline(iss, filePath);
            if (!filePath.empty() && filePath.front() == ' ') filePath.erase(0, 1);
            if (!filePath.empty()) {
                std::string lastModified = date + " " + time;
                handleDeltaUpload(clientSocket, filePath, totalSize, lastModified);
            }
            else {
                sendResponse(clientSocket, "ERROR Invalid delta_upload command format");
            }
        }
        else {
            sendResponse(clientSocket, "ERROR Invalid delta_upload command format");
        }
    }
    else if (cmd == "RESUME_DOWNLOAD") {
        // 协议格式: RESUME_DOWNLOAD <offset> <filePath（可含空格）>
        uint64_t offset;
        std::string filePath;
        if (iss >> offset) {
            std::getline(iss, filePath);
            if (!filePath.empty() && filePath.front() == ' ') filePath.erase(0, 1);
            if (!filePath.empty()) {
                handleResumeDownload(clientSocket, filePath, offset);
            }
            else {
                sendResponse(clientSocket, "ERROR Invalid resume_download command format");
            }
        }
        else {
            sendResponse(clientSocket, "ERROR Invalid resume_download command format");
        }
    }
    else if (cmd == "DELTA_DOWNLOAD") {
        // 协议格式: DELTA_DOWNLOAD <filePath（可含空格）>
        std::string filePath;
        if (std::getline(iss, filePath)) {
            if (!filePath.empty() && filePath.front() == ' ') filePath.erase(0, 1);
            if (!filePath.empty()) {
                handleDeltaDownload(clientSocket, filePath);
            }
            else {
                sendResponse(clientSocket, "ERROR Invalid delta_download command format");
            }
        }
        else {
            sendResponse(clientSocket, "ERROR Invalid delta_download command format");
        }
    }
    else if (cmd == "QUIT") {
        handleQuit(clientSocket);
    }
    else {
        sendResponse(clientSocket, "ERROR Unknown command");
    }
}

void FileSyncServer::handleUpload(SOCKET clientSocket, const std::string& filePath, uint64_t fileSize ,std::string lastModifiy_string) {
    // 安全检查：防止目录遍历攻击
    std::string safePath = filePath;
    std::replace(safePath.begin(), safePath.end(), '/', '\\');

    // 检查路径中是否包含".."（上级目录）
    if (safePath.find("..") != std::string::npos) {
        sendResponse(clientSocket, "ERROR Invalid file path");
        return;
    }

    // 构建完整路径
    fs::path fullPath = fs::path(baseDirectory) / safePath;

    // 确保目录存在
    fs::create_directories(fullPath.parent_path());

    std::cout << "Receiving file: " << fullPath.string() << " (" << fileSize << " bytes)" << std::endl;

    // 发送准备就绪响应
    if (!sendResponse(clientSocket, "READY")) {
        return;
    }

    // 接收文件数据
    if (receiveFileData(clientSocket, fullPath.string(), fileSize)) {
        // 更新文件清单
        std::lock_guard<std::mutex> lock(filesMutex);

        FileInfo info;
        info.path = safePath;
        info.size = fileSize;

        try {

            // 获取文件最后修改时间
            std::tm tm = {};
            std::istringstream timeStream(lastModifiy_string);

            // 尝试解析时间，支持多种格式
            bool timeParsed = false;

            // 尝试标准格式: YYYY-MM-DD HH:MM:SS
            if (lastModifiy_string.find('-') != std::string::npos && lastModifiy_string.find(':') != std::string::npos) {
                // 尝试完整格式
                timeStream >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
                if (!timeStream.fail()) {
                    timeParsed = true;
                }
            }
            if (timeParsed) {

                time_t timeValue = std::mktime(&tm);  // 将本地时间转换为 UTC 时间戳
                info.lastModified = std::chrono::system_clock::from_time_t(timeValue) + std::chrono::hours(8);
            }
            else {
                std::cerr << "Warning: Failed to parse time string: '" << lastModifiy_string
                    << "' for file: " << info.path << std::endl;

                // 如果解析失败，尝试作为时间戳处理
                try {
                    long long timestamp = std::stoll(lastModifiy_string);
                    info.lastModified = std::chrono::system_clock::from_time_t(timestamp);
                }
                catch (...) {
                    // 最后使用当前时间
                    info.lastModified = std::chrono::system_clock::now();
                }
            }

            setFileLastModified(fullPath.string(), info.lastModified);

           
        }
        catch (...) {
            // 如果获取时间失败，使用当前时间
            info.lastModified = std::chrono::system_clock::now();
        }

        info.hash = calculateFileHash(fullPath.string());

        serverFiles[safePath] = info;

        sendResponse(clientSocket, "SUCCESS Upload completed");
        std::cout << "File uploaded successfully: " << safePath << std::endl;
    }
    else {
        sendResponse(clientSocket, "ERROR File upload failed");
        std::cerr << "File upload failed: " << safePath << std::endl;
    }
}

bool FileSyncServer::receiveFileData(SOCKET clientSocket, const std::string& filePath, uint64_t fileSize) {
    fs::path path(filePath);
    std::ofstream file(path, std::ios::binary);
    if (!file) {
        std::cerr << "Cannot create file: " << filePath << std::endl;
        return false;
    }

    const size_t bufferSize = 8192;
    char buffer[bufferSize];
    uint64_t totalReceived = 0;

    while (totalReceived < fileSize) {
        uint64_t remaining = fileSize - totalReceived;
        size_t chunkSize = static_cast<size_t>(std::min<uint64_t>(bufferSize, remaining));

        int bytesReceived = recv(clientSocket, buffer, static_cast<int>(chunkSize), 0);

        if (bytesReceived == SOCKET_ERROR || bytesReceived == 0) {
            std::cerr << "Receive file data failed" << std::endl;
            file.close();
            fs::remove(filePath); // 删除不完整的文件
            return false;
        }

        file.write(buffer, bytesReceived);
        totalReceived += bytesReceived;

        // 显示进度
        if (fileSize > 0) {
            int progress = static_cast<int>((totalReceived * 100) / fileSize);
            std::cout << "\rProgress: " << progress << "%" << std::flush;
        }
    }

    std::cout << std::endl;
    file.close();

    // 验证文件大小
    try {
        if (fs::file_size(filePath) != fileSize) {
            std::cerr << "File size mismatch" << std::endl;
            fs::remove(filePath);
            return false;
        }
    }
    catch (...) {
        std::cerr << "Failed to get file size after upload" << std::endl;
        fs::remove(filePath);
        return false;
    }
    updateFileManifest();
   
    return true;
}

void FileSyncServer::handleDownload(SOCKET clientSocket, const std::string& filePath) {
    std::lock_guard<std::mutex> lock(filesMutex);

    // 查找文件
    auto it = serverFiles.find(filePath);
    if (it == serverFiles.end()) {
        // 检查文件是否实际存在
        fs::path fullPath = fs::path(baseDirectory) / filePath;
        if (!fs::exists(fullPath)) {
            sendResponse(clientSocket, "ERROR File not found");
            return;
        }

        // 如果清单中没有，但文件存在，添加到清单
        FileInfo info;
        info.path = filePath;

        try {
            info.size = fs::file_size(fullPath);
            auto ft = fs::last_write_time(fullPath);
            info.lastModified = fileTimeToSystemClock(ft);
            info.hash = calculateFileHash(fullPath.string());

            serverFiles[filePath] = info;
            it = serverFiles.find(filePath);
        }
        catch (...) {
            sendResponse(clientSocket, "ERROR Cannot access file");
            return;
        }
    }

    // 发送文件大小
    std::stringstream response;
    response << "SIZE " << it->second.size;
    if (!sendResponse(clientSocket, response.str())) {
        return;
    }

    // 等待客户端准备就绪
    std::string clientResponse = receiveCommand(clientSocket);
    if (clientResponse != "READY") {
        std::cerr << "Client not ready: " << clientResponse << std::endl;
        return;
    }

    // 发送文件
    fs::path fullPath = fs::path(baseDirectory) / filePath;
    if (sendFileData(clientSocket, fullPath.string())) {
        //发送文件哈希
       
    /*    sendResponse(clientSocket, it->second.hash);*/
        std::cout << "File downloaded: " << filePath << std::endl;
    }
    else {
        sendResponse(clientSocket, "ERROR File download failed");
    }
}

bool FileSyncServer::sendFileData(SOCKET clientSocket, const std::string& filePath) {
     fs::path path(filePath);
    std::ifstream file(path, std::ios::binary);
    
   

    if (!file.is_open()) {
        std::cerr << "Cannot open file: " << filePath << std::endl;
        return false;
    }

    uint64_t fileSize = 0;
    try {
        fileSize = fs::file_size(filePath);
    }
    catch (...) {
        std::cerr << "Cannot get file size: " << filePath << std::endl;
        file.close();
        return false;
    }

    const size_t bufferSize = 8192;
    char buffer[bufferSize];
    uint64_t totalSent = 0;

    while (file.read(buffer, bufferSize) || file.gcount() > 0) {
        int bytesToSend = static_cast<int>(file.gcount());
        int offset = 0;

        while (offset < bytesToSend) {
            int bytesSent = send(clientSocket, buffer + offset, bytesToSend - offset, 0);
            if (bytesSent == SOCKET_ERROR || bytesSent == 0) {
                std::cerr << "Send file data failed: " << WSAGetLastError() << std::endl;
                return false;
            }
            offset += bytesSent;
        }

        totalSent += bytesToSend;

        // 显示进度
        if (fileSize > 0) {
            int progress = static_cast<int>((totalSent * 100) / fileSize);
            std::cout << "\rProgress: " << progress << "%" << std::flush;
        }
    }

    std::cout << std::endl;
    file.close();

    return totalSent == fileSize;
}

// 从指定 offset 开始发送文件数据（用于断点续传下载）
bool FileSyncServer::sendFileDataFromOffset(SOCKET clientSocket, const std::string& filePath, uint64_t offset) {
    fs::path path(filePath);
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        std::cerr << "Cannot open file: " << filePath << std::endl;
        return false;
    }

    uint64_t fileSize = 0;
    try {
        fileSize = fs::file_size(filePath);
    }
    catch (...) {
        std::cerr << "Cannot get file size: " << filePath << std::endl;
        return false;
    }

    if (offset > fileSize) {
        std::cerr << "Invalid offset " << offset << " > fileSize " << fileSize << std::endl;
        return false;
    }

    file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);

    const size_t bufferSize = 65536;
    char buffer[bufferSize];
    uint64_t totalSent = offset;

    while (file.read(buffer, bufferSize) || file.gcount() > 0) {
        int bytesToSend = static_cast<int>(file.gcount());
        int off = 0;
        while (off < bytesToSend) {
            int bytesSent = send(clientSocket, buffer + off, bytesToSend - off, 0);
            if (bytesSent == SOCKET_ERROR || bytesSent == 0) {
                std::cerr << "Send file data failed: " << WSAGetLastError() << std::endl;
                return false;
            }
            off += bytesSent;
        }
        totalSent += bytesToSend;
        if (fileSize > 0) {
            int progress = static_cast<int>((totalSent * 100) / fileSize);
            std::cout << "\rProgress: " << progress << "%" << std::flush;
        }
    }
    std::cout << std::endl;
    file.close();

    sendResponse(clientSocket, "DONE");
    return totalSent == fileSize;
}

// 断点续传下载：协议格式 RESUME_DOWNLOAD <offset> <filePath>
void FileSyncServer::handleResumeDownload(SOCKET clientSocket, const std::string& filePath, uint64_t clientOffset) {
    fs::path fullPath = fs::path(baseDirectory) / filePath;

    if (!fs::exists(fullPath)) {
        sendResponse(clientSocket, "ERROR File not found");
        return;
    }

    uint64_t fileSize = fs::file_size(fullPath);

    // offset 合法性检查：若客户端 offset >= 文件大小，说明已下载完毕
    if (clientOffset >= fileSize) {
        sendResponse(clientSocket, "RESUME_OFFSET " + std::to_string(fileSize));
        sendResponse(clientSocket, "DONE");
        std::cout << "Resume download: " << filePath << " already complete (offset=" << clientOffset << ")" << std::endl;
        return;
    }

    // 告知客户端从哪里开始（同时告知总大小）
    sendResponse(clientSocket, "RESUME_SIZE " + std::to_string(fileSize) + " " + std::to_string(clientOffset));

    // 等待客户端 READY
    std::string ready = receiveCommand(clientSocket);
    if (ready != "READY") {
        std::cerr << "Client not ready for resume download: " << ready << std::endl;
        return;
    }

    std::cout << "Resume download: " << filePath
        << " offset=" << clientOffset << "/" << fileSize << std::endl;

    sendFileDataFromOffset(clientSocket, fullPath.string(), clientOffset);
}

// 增量下载：协议格式 DELTA_DOWNLOAD <filePath>
// 客户端先发本地块校验，服务端只发变化块
void FileSyncServer::handleDeltaDownload(SOCKET clientSocket, const std::string& filePath) {
    fs::path fullPath = fs::path(baseDirectory) / filePath;

    if (!fs::exists(fullPath)) {
        sendResponse(clientSocket, "ERROR File not found");
        return;
    }

    uint64_t fileSize = fs::file_size(fullPath);
    const uint32_t blockSize = 65536;
    uint32_t totalBlocks = static_cast<uint32_t>((fileSize + blockSize - 1) / blockSize);

    // 告知客户端文件总大小和块信息，让客户端发本地块校验
    sendResponse(clientSocket, "DELTA_INFO " + std::to_string(fileSize)
        + " " + std::to_string(totalBlocks) + " " + std::to_string(blockSize));

    // 接收客户端的块校验列表
    std::map<uint32_t, uint64_t> clientChecksums;
    while (true) {
        std::string line = receiveCommand(clientSocket);
        if (line.empty()) return;
        if (line == "CHECKSUMS_END") break;

        size_t sep = line.find('|');
        if (sep == std::string::npos) continue;
        try {
            uint32_t idx = static_cast<uint32_t>(std::stoul(line.substr(0, sep)));
            uint64_t checksum = std::stoull(line.substr(sep + 1));
            clientChecksums[idx] = checksum;
        }
        catch (...) { continue; }
    }

    std::cout << "Delta download: " << filePath
        << " client_blocks=" << clientChecksums.size()
        << " total=" << totalBlocks << std::endl;

    sendDeltaBlocks(clientSocket, fullPath.string(), clientChecksums, blockSize, fileSize);
}

bool FileSyncServer::sendDeltaBlocks(SOCKET clientSocket, const std::string& filePath,
    const std::map<uint32_t, uint64_t>& clientChecksums,
    uint32_t blockSize, uint64_t totalSize) {
    std::ifstream file(filePath, std::ios::binary);
    if (!file.is_open()) {
        sendResponse(clientSocket, "ERROR Cannot open file");
        return false;
    }

    const uint32_t bSize = blockSize;
    std::vector<char> buffer(bSize);
    uint32_t blockIndex = 0;
    std::vector<std::pair<uint32_t, std::vector<char>>> changedBlocks;

    while (file) {
        file.read(buffer.data(), bSize);
        std::streamsize bytesRead = file.gcount();
        if (bytesRead <= 0) break;

        std::vector<char> blockData(buffer.begin(), buffer.begin() + bytesRead);

        // 计算校验和
        uint64_t byteSum = 0;
        for (unsigned char c : blockData) byteSum += c;
        uint64_t checksum = (static_cast<uint64_t>(bytesRead) << 32) | (byteSum & 0xFFFFFFFF);

        auto it = clientChecksums.find(blockIndex);
        if (it == clientChecksums.end() || it->second != checksum) {
            changedBlocks.push_back({ blockIndex, std::move(blockData) });
        }
        blockIndex++;
    }
    file.close();

    uint32_t totalBlocks = static_cast<uint32_t>((totalSize + bSize - 1) / bSize);
    std::cout << "Delta download: changed=" << changedBlocks.size()
        << "/" << totalBlocks << " blocks" << std::endl;

    // 发送变化块数量
    sendResponse(clientSocket, "CHANGED_BLOCKS " + std::to_string(changedBlocks.size()));

    for (const auto& blk : changedBlocks) {
        uint32_t idx = blk.first;
        const auto& data = blk.second;

        sendResponse(clientSocket, "BLOCK " + std::to_string(idx) + " " + std::to_string(data.size()));

        uint32_t sent = 0;
        while (sent < data.size()) {
            int n = send(clientSocket, data.data() + sent,
                static_cast<int>(data.size() - sent), 0);
            if (n == SOCKET_ERROR || n == 0) {
                std::cerr << "Send delta block failed: " << WSAGetLastError() << std::endl;
                return false;
            }
            sent += n;
        }
    }

    sendResponse(clientSocket, "DELTA_DONE");
    return true;
}

void FileSyncServer::handleGetManifest(SOCKET clientSocket) {
    std::lock_guard<std::mutex> lock(filesMutex);

    // 发送清单开始标记
    sendResponse(clientSocket, "MANIFEST_START");

    // 发送每个文件的信息
    for (const auto& pair : serverFiles) {
        const std::string& path = pair.first;
        const FileInfo& info = pair.second;

        std::stringstream line;

        // 将时间转换为字符串
    
        std::string  timeBuffer = formatTimePoint(info.lastModified);
        line << path << "|"
            << info.size << "|"
            << timeBuffer << "|"
            << info.hash;

        sendResponse(clientSocket, line.str());
    }

    // 发送清单结束标记
    sendResponse(clientSocket, "MANIFEST_END");

    std::cout << "Sent manifest with " << serverFiles.size() << " files" << std::endl;
}

void FileSyncServer::handleDelete(SOCKET clientSocket, const std::string& filePath) {
    std::lock_guard<std::mutex> lock(filesMutex);

    auto it = serverFiles.find(filePath);
    if (it == serverFiles.end()) {
        sendResponse(clientSocket, "ERROR File not found in manifest");
        return;
    }

    // 构建完整路径
    fs::path fullPath = fs::path(baseDirectory) / filePath;

    // 删除文件
    if (fs::remove(fullPath)) {
        // 从清单中移除
        serverFiles.erase(it);
        sendResponse(clientSocket, "SUCCESS File deleted");
        std::cout << "File deleted: " << filePath << std::endl;
    }
    else {
        sendResponse(clientSocket, "ERROR Failed to delete file");
        std::cerr << "Failed to delete file: " << filePath << std::endl;
    }
}

void FileSyncServer::handleQuit(SOCKET clientSocket) {
    sendResponse(clientSocket, "GOODBYE");
    std::cout << "Client requested disconnect" << std::endl;
}

void FileSyncServer::cleanupClient(ClientConnection* client) {
    if (!client) return;

    // 标记为非活动
    client->active = false;

    // 关闭socket，并清理接收缓冲区
    if (client->socket != INVALID_SOCKET) {
        recvBuffers.erase(client->socket);
        closesocket(client->socket);
        client->socket = INVALID_SOCKET;
    }

    // 等待线程结束
    if (client->thread.joinable()) {
        client->thread.join();
    }

    // 从客户端列表中移除
    std::lock_guard<std::mutex> lock(clientsMutex);
    clients.erase(
        std::remove_if(clients.begin(), clients.end(),
            [client](const std::unique_ptr<ClientConnection>& c) {
                return c.get() == client;
            }),
        clients.end()
    );

    // 清理接收缓冲区
    recvBuffers.erase(client->socket);

    std::cout << "Client connection cleaned up" << std::endl;
}

std::string FileSyncServer::calculateFileHash(const std::string& filePath) {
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

    while (file.read(buffer, sizeof(buffer)) || file.gcount() > 0) {
        for (int i = 0; i < file.gcount(); i++) {
            byteSum += static_cast<unsigned char>(buffer[i]);
            byteCount++;
        }
    }

    // 组合：文件大小 + 字节和
    checksum = (byteCount << 32) | (byteSum & 0xFFFFFFFF);

    // 转换为十六进制字符串
    std::stringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(16) << checksum;
    return ss.str();
}

void FileSyncServer::updateFileManifest() {
    std::lock_guard<std::mutex> lock(filesMutex);
    serverFiles.clear();

    try {
        // 扫描基础目录中的所有文件
        for (const auto& entry : fs::recursive_directory_iterator(baseDirectory)) {
            if (entry.is_regular_file()) {
                try {
                    // 获取相对于基础目录的路径
                    std::string relativePath = fs::relative(entry.path(), baseDirectory).string();
                    std::replace(relativePath.begin(), relativePath.end(), '\\', '/');

                    FileInfo info;
                    info.path = relativePath;
                    info.size = entry.file_size();

                    auto ft = fs::last_write_time(entry);
                    info.lastModified = fileTimeToSystemClock(ft);

                    // info.hash = calculateFileHash(entry.path().string());

                    serverFiles[relativePath] = info;
                }
                catch (const fs::filesystem_error& ex) {
                    std::cerr << "Error processing file " << entry.path() << ": " << ex.what() << std::endl;
                }
            }
        }

        std::cout << "Updated manifest: " << serverFiles.size() << " files" << std::endl;
    }
    catch (const fs::filesystem_error& ex) {
        std::cerr << "Error updating manifest: " << ex.what() << std::endl;
    }
}

void FileSyncServer::loadFileManifest() {
    fs::path manifestPath = fs::path(baseDirectory) / "server_manifest.txt";

    if (!fs::exists(manifestPath)) {
        std::cout << "No existing manifest found. Scanning directory..." << std::endl;
        updateFileManifest();
        
        return;
    }

    std::ifstream manifest(manifestPath);
    if (!manifest) {
        std::cerr << "Cannot open manifest file" << std::endl;
        return;
    }

    std::lock_guard<std::mutex> lock(filesMutex);
    serverFiles.clear();

    std::string line;
    int fileCount = 0;

    while (std::getline(manifest, line)) {
        if (line.empty()) continue;

        std::istringstream iss(line);
        std::string path, sizeStr, timeStr, hash;

        if (std::getline(iss, path, '|') &&
            std::getline(iss, sizeStr, '|') &&
            std::getline(iss, timeStr, '|') &&
            std::getline(iss, hash)) {

            try {
                FileInfo info;
                info.path = path;
                info.size = std::stoull(sizeStr);
                info.hash = hash;

                // 解析时间字符串
                std::tm tm = {};
                std::istringstream timeStream(timeStr);
                timeStream >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
                auto timePoint = std::chrono::system_clock::from_time_t(std::mktime(&tm));
                info.lastModified = timePoint;

                serverFiles[path] = info;
                fileCount++;
            }
            catch (...) {
                std::cerr << "Error parsing manifest line: " << line << std::endl;
            }
        }
    }

    manifest.close();
    std::cout << "Loaded manifest with " << fileCount << " files" << std::endl;
}

void FileSyncServer::saveFileManifest() {
    fs::path manifestPath = fs::path(baseDirectory) / "server_manifest.txt";

    std::ofstream manifest(manifestPath);
    if (!manifest) {
        std::cerr << "Cannot create manifest file" << std::endl;
        return;
    }

    std::lock_guard<std::mutex> lock(filesMutex);

    for (const auto& pair : serverFiles) {
        const std::string& path = pair.first;
        const FileInfo& info = pair.second;

        // 将时间转换为字符串
        auto timeT = std::chrono::system_clock::to_time_t(info.lastModified);
        std::tm tm;
        localtime_s(&tm, &timeT);
        char timeBuffer[64];
        strftime(timeBuffer, sizeof(timeBuffer), "%Y-%m-%d %H:%M:%S", &tm);

        manifest << path << "|"
            << info.size << "|"
            << timeBuffer << "|"
            << info.hash << "\n";
    }

    manifest.close();
    std::cout << "Saved manifest with " << serverFiles.size() << " files" << std::endl;
}



std::string FileSyncServer::formatTimePoint(const std::chrono::system_clock::time_point& tp) {
    std::time_t timeT = std::chrono::system_clock::to_time_t(tp);
    std::tm tm;

    if (gmtime_s(&tm, &timeT) != 0) {
        return "时间转换错误";
    }

    std::ostringstream oss;

    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

bool FileSyncServer::setFileLastModified(const std::string& filePath,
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

fs::file_time_type FileSyncServer::systemClockToFileTime(const std::chrono::system_clock::time_point& sys_tp_utc8) {
    using namespace std::chrono;

    // 1. 你的 sys_tp_utc8 实际上是 UTC-8，先转回 UTC
    auto utc_time = sys_tp_utc8 - hours(8);

    // 2. 转换到文件系统时间
    auto ft = fs::file_time_type::clock::now() +
        (utc_time - system_clock::now());

    return ft;
}

// ============================================================
// 断点续传：RESUME_UPLOAD
// ============================================================

void FileSyncServer::handleResumeUpload(SOCKET clientSocket, const std::string& filePath,
    uint64_t totalSize, const std::string& lastModified) {
    // 安全检查
    std::string safePath = filePath;
    std::replace(safePath.begin(), safePath.end(), '/', '\\');
    if (safePath.find("..") != std::string::npos) {
        sendResponse(clientSocket, "ERROR Invalid file path");
        return;
    }

    fs::path fullPath = fs::path(baseDirectory) / safePath;
    fs::path tmpPath = fs::path(fullPath.string() + ".tmp");
    fs::create_directories(fullPath.parent_path());

    // 查询临时文件大小作为续传偏移（中断后续传找 .tmp）
    uint64_t offset = 0;
    if (fs::exists(tmpPath)) {
        try {
            offset = fs::file_size(tmpPath);
        }
        catch (...) { offset = 0; }
        // 临时文件比期望大（损坏），从头开始
        if (offset >= totalSize) {
            offset = 0;
            fs::remove(tmpPath);
        }
    }

    // 告知客户端续传起点
    sendResponse(clientSocket, "RESUME_OFFSET " + std::to_string(offset));

    std::cout << "Resume upload: " << safePath
        << " offset=" << offset << "/" << totalSize << std::endl;

    // 接收剩余数据写入临时文件
    if (receiveFileDataAppend(clientSocket, tmpPath.string(), totalSize, offset)) {
        // 上传完整，重命名临时文件为正式文件
        std::error_code ec;
        fs::rename(tmpPath, fullPath, ec);
        if (ec) {
            fs::copy_file(tmpPath, fullPath, fs::copy_options::overwrite_existing, ec);
            if (!ec) fs::remove(tmpPath);
            else {
                sendResponse(clientSocket, "ERROR Failed to finalize upload");
                return;
            }
        }

        std::lock_guard<std::mutex> lock(filesMutex);

        FileInfo info;
        info.path = safePath;
        info.size = totalSize;

        try {
            std::tm tm = {};
            std::istringstream timeStream(lastModified);
            timeStream >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
            if (!timeStream.fail()) {
                time_t timeValue = std::mktime(&tm);
                info.lastModified = std::chrono::system_clock::from_time_t(timeValue)
                    + std::chrono::hours(8);
            }
            else {
                info.lastModified = std::chrono::system_clock::now();
            }
            setFileLastModified(fullPath.string(), info.lastModified);
        }
        catch (...) {
            info.lastModified = std::chrono::system_clock::now();
        }

        info.hash = calculateFileHash(fullPath.string());
        serverFiles[safePath] = info;

        sendResponse(clientSocket, "SUCCESS Resume upload completed");
        std::cout << "Resume upload completed: " << safePath << std::endl;
    }
    else {
        // 上传中断，保留 .tmp 文件，下次可以续传
        sendResponse(clientSocket, "ERROR Resume upload failed");
    }
}

bool FileSyncServer::receiveFileDataAppend(SOCKET clientSocket, const std::string& filePath,
    uint64_t totalSize, uint64_t offset) {
    // offset == 0 时覆写，否则追加
    std::ios::openmode mode = std::ios::binary;
    if (offset > 0) {
        mode |= std::ios::app;
    }

    std::ofstream file(fs::path(filePath), mode);
    if (!file) {
        std::cerr << "Cannot open file for append: " << filePath << std::endl;
        return false;
    }

    const size_t bufferSize = 8192;
    char buffer[bufferSize];
    uint64_t remaining = totalSize - offset;
    uint64_t totalReceived = 0;

    while (totalReceived < remaining) {
        uint64_t left = remaining - totalReceived;
        size_t chunkSize = static_cast<size_t>(std::min<uint64_t>(bufferSize, left));

        int bytesReceived = recv(clientSocket, buffer, static_cast<int>(chunkSize), 0);
        if (bytesReceived == SOCKET_ERROR || bytesReceived == 0) {
            std::cerr << "Receive file data (append) failed" << std::endl;
            file.close();
            return false;
        }

        file.write(buffer, bytesReceived);
        totalReceived += bytesReceived;

        if (totalSize > 0) {
            int progress = static_cast<int>(((offset + totalReceived) * 100) / totalSize);
            std::cout << "\rProgress: " << progress << "%" << std::flush;
        }
    }

    std::cout << std::endl;
    file.close();

    try {
        if (fs::file_size(filePath) != totalSize) {
            std::cerr << "File size mismatch after resume" << std::endl;
            return false;
        }
    }
    catch (...) {
        return false;
    }

    return true;
}

// ============================================================
// 块差异增量传输：DELTA_UPLOAD
// ============================================================

std::vector<BlockInfo> FileSyncServer::calculateBlockChecksums(const std::string& filePath,
    uint32_t blockSize) {
    std::vector<BlockInfo> blocks;
    std::ifstream file(fs::path(filePath), std::ios::binary);
    if (!file) return blocks;

    uint32_t blockIndex = 0;
    std::vector<char> buffer(blockSize);

    while (file) {
        file.read(buffer.data(), blockSize);
        std::streamsize bytesRead = file.gcount();
        if (bytesRead <= 0) break;

        uint64_t byteSum = 0;
        for (std::streamsize i = 0; i < bytesRead; i++) {
            byteSum += static_cast<unsigned char>(buffer[i]);
        }
        // checksum = (actualSize << 32) | (byteSum & 0xFFFFFFFF)
        uint64_t checksum = (static_cast<uint64_t>(bytesRead) << 32) | (byteSum & 0xFFFFFFFF);

        BlockInfo bi;
        bi.blockIndex = blockIndex++;
        bi.blockSize = static_cast<uint32_t>(bytesRead);
        bi.checksum = checksum;
        blocks.push_back(bi);
    }

    return blocks;
}

bool FileSyncServer::applyDeltaBlocks(SOCKET clientSocket, const std::string& filePath,
    uint64_t totalSize, uint32_t blockSize) {
    // 接收变化块数量
    std::string countLine = receiveCommand(clientSocket);
    std::cerr << "[DEBUG] applyDeltaBlocks got: '" << countLine << "'" << std::endl;
    if (countLine.find("CHANGED_BLOCKS ") != 0) {
        std::cerr << "Expected CHANGED_BLOCKS, got: " << countLine << std::endl;
        return false;
    }
    uint32_t changedCount = std::stoul(countLine.substr(15));

    // 收集所有变化块数据
    // map: blockIndex -> data
    std::map<uint32_t, std::vector<char>> changedBlocks;

    for (uint32_t i = 0; i < changedCount; i++) {
        // 接收块头：BLOCK <index> <size>
        std::string blockHeader = receiveCommand(clientSocket);
        if (blockHeader.find("BLOCK ") != 0) {
            std::cerr << "Expected BLOCK header, got: " << blockHeader << std::endl;
            return false;
        }
        std::istringstream bhss(blockHeader.substr(6));
        uint32_t idx;
        uint32_t bSize;
        bhss >> idx >> bSize;

        // 接收块数据（二进制，bSize 字节）
        std::vector<char> data(bSize);
        if (!receiveRawBytes(clientSocket, data.data(), bSize)) {
            std::cerr << "Failed to receive block data" << std::endl;
            return false;
        }
        changedBlocks[idx] = std::move(data);
    }

    // 重组文件：读取原文件各块，替换变化的块
    fs::path tempPath = fs::path(filePath).parent_path() / (fs::path(filePath).filename().string() + ".delta_tmp");

    // 读取原文件（若存在）
    std::vector<std::vector<char>> originalBlocks;
    {
        std::ifstream orig(fs::path(filePath), std::ios::binary);
        if (orig) {
            std::vector<char> buf(blockSize);
            while (orig) {
                orig.read(buf.data(), blockSize);
                std::streamsize n = orig.gcount();
                if (n <= 0) break;
                originalBlocks.push_back(std::vector<char>(buf.data(), buf.data() + n));
            }
        }
    }

    // 计算新文件总块数（向上取整）
    uint32_t totalBlocks = static_cast<uint32_t>((totalSize + blockSize - 1) / blockSize);

    // 写临时文件（用 fs::path 支持中文路径）
    std::ofstream tmpFile(fs::path(tempPath), std::ios::binary);
    if (!tmpFile) {
        std::cerr << "Cannot create temp file: " << tempPath << std::endl;
        return false;
    }

    for (uint32_t i = 0; i < totalBlocks; i++) {
        auto it = changedBlocks.find(i);
        if (it != changedBlocks.end()) {
            // 写入变化块
            tmpFile.write(it->second.data(), it->second.size());
        }
        else if (i < originalBlocks.size()) {
            // 复用原文件块
            tmpFile.write(originalBlocks[i].data(), originalBlocks[i].size());
        }
        else {
            std::cerr << "Missing block " << i << " in delta reconstruction" << std::endl;
            tmpFile.close();
            fs::remove(tempPath);
            return false;
        }
    }
    tmpFile.close();

    // 验证大小
    try {
        if (fs::file_size(tempPath) != totalSize) {
            std::cerr << "Delta reconstruction size mismatch" << std::endl;
            fs::remove(tempPath);
            return false;
        }
    }
    catch (...) {
        fs::remove(tempPath);
        return false;
    }

    // 替换原文件
    try {
        if (fs::exists(filePath)) {
            fs::remove(filePath);
        }
        fs::rename(tempPath, filePath);
    }
    catch (...) {
        fs::remove(tempPath);
        return false;
    }
    return true;
}

void FileSyncServer::handleDeltaUpload(SOCKET clientSocket, const std::string& filePath,
    uint64_t totalSize, const std::string& lastModified) {
    // 安全检查
    std::string safePath = filePath;
    std::replace(safePath.begin(), safePath.end(), '/', '\\');
    if (safePath.find("..") != std::string::npos) {
        sendResponse(clientSocket, "ERROR Invalid file path");
        return;
    }

    fs::path fullPath = fs::path(baseDirectory) / safePath;
    fs::create_directories(fullPath.parent_path());

    const uint32_t blockSize = 65536; // 64KB

    // 文件不存在时，直接拒绝 Delta，让客户端回退到全量上传
    if (!fs::exists(fullPath)) {
        sendResponse(clientSocket, "NO_BASE_FILE");
        std::cout << "Delta upload rejected (no base file): " << safePath << std::endl;
        return;
    }

    // 计算现有文件的块校验
    std::vector<BlockInfo> blocks = calculateBlockChecksums(fullPath.string(), blockSize);
    uint32_t blockCount = static_cast<uint32_t>(blocks.size());

    // 发送块信息给客户端
    sendResponse(clientSocket, "BLOCKS_INFO " + std::to_string(blockCount)
        + " " + std::to_string(blockSize));

    for (const auto& b : blocks) {
        std::string line = std::to_string(b.blockIndex) + "|" + std::to_string(b.checksum);
        sendResponse(clientSocket, line);
    }
    sendResponse(clientSocket, "BLOCKS_END");

    std::cout << "Delta upload: " << safePath
        << " existing_blocks=" << blockCount << std::endl;

    // 接收并应用变化块
    if (applyDeltaBlocks(clientSocket, fullPath.string(), totalSize, blockSize)) {
        std::lock_guard<std::mutex> lock(filesMutex);

        FileInfo info;
        info.path = safePath;
        info.size = totalSize;

        try {
            std::tm tm = {};
            std::istringstream timeStream(lastModified);
            timeStream >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
            if (!timeStream.fail()) {
                time_t timeValue = std::mktime(&tm);
                info.lastModified = std::chrono::system_clock::from_time_t(timeValue)
                    + std::chrono::hours(8);
            }
            else {
                info.lastModified = std::chrono::system_clock::now();
            }
            setFileLastModified(fullPath.string(), info.lastModified);
        }
        catch (...) {
            info.lastModified = std::chrono::system_clock::now();
        }

        info.hash = calculateFileHash(fullPath.string());
        serverFiles[safePath] = info;

        sendResponse(clientSocket, "SUCCESS Delta upload completed");
        std::cout << "Delta upload completed: " << safePath << std::endl;
    }
    else {
        sendResponse(clientSocket, "ERROR Delta upload failed");
    }
}