#include "../hierarchy/OwnerRetirementWait.hpp"
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <thread>

struct Owner {
    std::atomic<bool>& entered;
    std::atomic<bool>& release;
    std::atomic<int>& usage;
    ~Owner() {
        entered.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire)) std::this_thread::yield();
        usage.store(0, std::memory_order_release);
    }
};
int main() {
    using namespace std::chrono_literals;
    std::atomic<bool> entered{false}, release{false};
    std::atomic<int> usage{1};
    auto owner=std::shared_ptr<Owner>(new Owner{entered,release,usage});
    std::weak_ptr<Owner> weak=owner;
    std::thread producer([owner=std::move(owner)]() mutable { owner.reset(); });
    while (!entered.load(std::memory_order_acquire)) std::this_thread::yield();
    if (!weak.expired() || usage.load()!=1) { release=true; producer.join(); return 1; }
    bool saw_charge=false;
    bool complete=Slic3r::GUI::PageHoverTest::wait_for_owner_retirement(weak,[&] {
        const auto value=usage.load(std::memory_order_acquire);
        if (value==1) { saw_charge=true; release.store(true,std::memory_order_release); }
        return value;
    },0,std::chrono::steady_clock::now()+2s);
    release=true; producer.join();
    if (!complete || !saw_charge || usage.load()!=0 || !weak.expired()) return 2;

    entered=false; release=false; usage=1;
    owner=std::shared_ptr<Owner>(new Owner{entered,release,usage}); weak=owner;
    std::thread slow([owner=std::move(owner)]() mutable { owner.reset(); });
    while (!entered.load(std::memory_order_acquire)) std::this_thread::yield();
    const auto deadline=std::chrono::steady_clock::now()+30ms;
    complete=Slic3r::GUI::PageHoverTest::wait_for_owner_retirement(weak,[&] {
        return usage.load(std::memory_order_acquire);
    },0,deadline);
    const bool charged=usage.load()==1;
    release=true; slow.join();
    if (complete || !charged || usage.load()!=0) return 3;
    entered=false; release=false; usage=1;
    owner=std::shared_ptr<Owner>(new Owner{entered,release,usage}); weak=owner;
    complete=Slic3r::GUI::PageHoverTest::wait_for_owner_retirement(weak,[&] { return usage.load(); },
        0,std::chrono::steady_clock::now()+30ms);
    const bool still_owned=!weak.expired() && usage.load()==1;
    release=true; owner.reset(); weak.reset();
    if (complete || !still_owned || usage.load()!=0) return 4;
    std::cout << "owner retirement waits for charge and respects deadline\n";
}
