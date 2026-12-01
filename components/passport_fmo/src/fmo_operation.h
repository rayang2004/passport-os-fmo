#pragma once
#include <atomic>
namespace fmo {
// HTTP owns requested; the audio worker alone owns parked. Never free an
// audio buffer until the worker has acknowledged, including cancellation.
class OperationGate {
    enum State {Idle,Requested,Parked,Resuming};
    std::atomic<bool> active_{false};
    std::atomic<State> state_{Idle};
    std::atomic<unsigned> revision_{0};
public:
    void active(bool value){active_=value;}
    bool active()const{return active_.load();}
    bool request(){State expected=Idle;return state_.compare_exchange_strong(expected,Requested);}
    void cancel(){
        State expected=Parked;
        if(!state_.compare_exchange_strong(expected,Resuming)){
            expected=Requested;state_.compare_exchange_strong(expected,Resuming);
        }
    }
    bool requested()const{const auto s=state_.load();return s==Requested||s==Parked;}
    void parked(bool value){
        if(value){State expected=Requested;state_.compare_exchange_strong(expected,Parked);}
        else {State expected=Resuming;state_.compare_exchange_strong(expected,Idle);}
    }
    bool ready()const{return !active_.load()||state_.load()==Parked;}
    void changed(){++revision_;}
    unsigned revision()const{return revision_.load();}
};
}
