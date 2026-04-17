#include "FileSyncServer.h"
#include <iostream>
#include <string>
#include <csignal>
// 全局服务器指针的定义
FileSyncServer* g_server = nullptr;  // 这里定义g_server

// 信号处理函数
void signalHandler(int signal) {
    if (signal == SIGINT || signal == SIGTERM) {
        std::cout << "\nReceived shutdown signal..." << std::endl;
        if (g_server) {
            g_server->stop();
        }
    }
}

// 设置信号处理
void setupSignalHandlers() {
#ifdef _WIN32
    signal(SIGINT, signalHandler);
    signal(SIGTERM, signalHandler);
#endif
}


int main() {
      SetConsoleOutputCP(CP_UTF8);
    std::cout << "========================================" << std::endl;
    std::cout << "      File Sync Server (C++17)         " << std::endl;
    std::cout << "========================================" << std::endl;

    // 配置服务器参数
    int port = 10000;
    std::string baseDir = "C:\\Users\\YDY\\Desktop\\base";

    std::cout << "Enter server port (default: 10000): ";
    std::string portStr;
    std::getline(std::cin, portStr);
    if (!portStr.empty()) {
        try {
            port = std::stoi(portStr);
            if (port < 1 || port > 65535) {
                std::cerr << "Invalid port number. Using default 10000" << std::endl;
                port = 10000;
            }
        }
        catch (...) {
            std::cerr << "Invalid port number. Using default 10000" << std::endl;
            port = 10000;
        }
    }

    std::cout << "Enter server base directory (default: D:\\leetcode): ";
    std::getline(std::cin, baseDir);
    if (baseDir.empty()) {
        baseDir = "C:\\Users\\YDY\\Desktop\\base";
    }

    // 创建服务器实例
    FileSyncServer server(port, baseDir);
    g_server = &server;

    // 设置信号处理
    setupSignalHandlers();

    // 启动服务器
    if (!server.start()) {
        std::cerr << "Failed to start server!" << std::endl;
        return 1;
    }

    // 显示服务器状态
    std::cout << "\nServer is running." << std::endl;
    std::cout << "Commands:" << std::endl;
    std::cout << "  status  - Show server status" << std::endl;
    std::cout << "  update  - Update file manifest" << std::endl;
    std::cout << "  stop    - Stop the server" << std::endl;
    std::cout << "  help    - Show this help" << std::endl;
    std::cout << "\nType 'stop' to shutdown server" << std::endl;

    // 命令循环
    std::string command;
    while (server.isServerRunning()) {
        std::cout << "\nserver> ";
        std::getline(std::cin, command);

        if (command == "status") {
            std::cout << "Server status: RUNNING" << std::endl;
            std::cout << "Port: " << port << std::endl;
            std::cout << "Base directory: " << baseDir << std::endl;
        }
        else if (command == "update") {
            // 现在可以正常调用，因为函数是公有的
            server.updateFileManifest();
           
            std::cout << "Manifest updated" << std::endl;
        }
        else if (command == "stop") {
            std::cout << "Shutting down server..." << std::endl;
            server.stop();
            break;
        }
        else if (command == "help") {
            std::cout << "Available commands:" << std::endl;
            std::cout << "  status  - Show server status" << std::endl;
            std::cout << "  update  - Update file manifest" << std::endl;
            std::cout << "  stop    - Stop the server" << std::endl;
            std::cout << "  help    - Show this help" << std::endl;
        }
        else if (command.empty()) {
            continue;
        }
        else {
            std::cout << "Unknown command. Type 'help' for available commands." << std::endl;
        }
    }

    std::cout << "Server shutdown complete." << std::endl;
    return 0;
}



