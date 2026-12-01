"""Exercise real select wakeup, APRS readability and bounded idle deadlines."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
source = r'''
#include "fmo_wait.h"
#include <cassert>
#include <future>
#include <chrono>
#include <thread>
using namespace std::chrono_literals;
int main(){
 fmo::IdleDeadline d(10000000);
 assert(d.milliseconds()==1000);
 d.include(10350500);assert(d.milliseconds()==350);
 d.include(9999999);assert(d.milliseconds()==1);
 fmo::WakeSocket w;assert(w.open());assert(w.open());
 // A notification preceding select must not be lost.
 w.notify();
 auto before=std::chrono::steady_clock::now();w.wait(-1,1000);
 assert(std::chrono::steady_clock::now()-before<500ms);
 // Notifications arriving after select begins must also wake it.
 auto pending=std::async(std::launch::async,[&]{w.wait(-1,1000);});
 std::this_thread::sleep_for(20ms);w.notify();
 assert(pending.wait_for(500ms)==std::future_status::ready);pending.get();
 w.wait(-1,1); // Consume the coalesced notification flag.
 int peer[2];assert(socketpair(AF_UNIX,SOCK_STREAM,0,peer)==0);
 pending=std::async(std::launch::async,[&]{w.wait(peer[0],1000);});
 std::this_thread::sleep_for(20ms);assert(send(peer[1],"x",1,0)==1);
 assert(pending.wait_for(500ms)==std::future_status::ready);pending.get();
 char byte;assert(recv(peer[0],&byte,1,0)==1);
 // Timeout still works when both inputs are quiet.
 before=std::chrono::steady_clock::now();w.wait(peer[0],30);
 assert(std::chrono::steady_clock::now()-before>=20ms);
 ::close(peer[0]);::close(peer[1]);
 w.close();w.notify();assert(!w.available());assert(w.open());w.close();
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-wait-") as temp:
    cpp = Path(temp) / "wait.cc"
    cpp.write_text(source)
    binary = Path(temp) / "wait"
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-pthread",
                    "-I" + str(root / "components/passport_fmo/src"),
                    str(cpp), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=10)
print("FMO event wait: PASS")
