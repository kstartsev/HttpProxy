#pragma once

#include "proxy.hpp"

#include <deque>
#include <mutex>
#include <thread>

class ClientWorker {
public:
    explicit ClientWorker(Proxy& proxy);
    ~ClientWorker();
    bool enqueue(Fd& fd);
    void stop();
    void join();

private:
    void run();
    void wake() const noexcept;

    Proxy& proxy_;
    Fd input_;
    Fd output_;
    std::mutex mutex_;
    std::deque<Fd> pending_;
    bool stopping_ = false;
    std::thread thread_;
};
