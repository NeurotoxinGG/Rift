#pragma once

#include "Rift/Support/Types.h"

#include <functional>
#include <span>
#include <string>
#include <vector>

namespace Rift {
struct JField;
}

namespace Rift::Runtime {

class Vm;
struct VmThread;
struct Object;
struct RClass;

// Objects the class library's boot built, saved by an executable at build time and restored when it runs: the
// module graph and boot layer, the built-in class loaders, and the caches the library marks as archivable. The
// library asks for them with CDS.initializeFromArchive from the static initializers of their holder classes.
class HeapArchive {
public:
    // Saves what the booted library left in the archivable fields. False, with the reason, when the graph holds
    // something that cannot outlive the process, such as a thread or a native handle.
    static bool Dump(Vm& vm, VmThread& t, std::vector<u8>& out, std::string& why);

    // Rebuilds the saved objects in the heap.
    bool Restore(Vm& vm, VmThread& t, std::span<const u8> bytes, std::string& why);
    // Sets the archivable static fields of c from the archive.
    void InitializeFrom(Vm& vm, VmThread& t, RClass* c);
    // Tells the runtime which module each package of the archived boot layer belongs to.
    void DefineModules(Vm& vm, VmThread& t);
    void ForEachRoot(const std::function<void(Object*&)>& f);
    // Whether the objects are in place, so holders may take them.
    bool Ready() const { return m_ready; }

private:
    struct Root {
        RClass* holder;
        JField* field;
        u32 object;
        // Classes of the objects it reaches, initialized before the program sees them: code that has an object
        // may assume its class is initialized.
        std::vector<RClass*> classes;
    };
    bool InitializeClasses(Vm& vm, VmThread& t, const std::vector<RClass*>& classes);
    std::vector<RClass*> m_moduleClasses;
    std::vector<Object*> m_objects;
    std::vector<Root> m_roots;
    std::vector<std::pair<std::string, u32>> m_packages;
    bool m_ready = false;
};

} // namespace Rift::Runtime
