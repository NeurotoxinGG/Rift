#include "Rift/Driver/BuildCommand.h"

#include "Rift/Analysis/PointsTo.h"
#include "Rift/Archive/JImageWriter.h"
#include "Rift/Cli/Command.h"
#include "Rift/Cli/Diagnostics.h"
#include "Rift/Cli/Progress.h"
#include "Rift/ClassFile/ClassPath.h"
#include "Rift/ClassFile/Descriptor.h"
#include "Rift/ClassFile/Opcodes.h"
#include "Rift/Driver/Bundle.h"
#include "Rift/Driver/Reachability.h"
#include "Rift/Driver/ClassPathOptions.h"
#include "Rift/Link/Linker.h"
#include "Rift/Runtime/Image.h"
#include "Rift/Runtime/Interpreter.h"
#include "Rift/Runtime/Jit.h"
#include "Rift/Runtime/Vm.h"
#include "Rift/Universe/ProxyGenerator.h"
#include "Rift/Universe/Universe.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <iterator>
#include <cstdio>
#include <format>
#include <fstream>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace Rift::Driver {

namespace {

// The class names a class file's constant pool mentions: class entries and the object types in descriptors.
// Dotted names in any bytes, such as reflection's class name strings and the plugin lists of resources, in internal form.
void DottedNames(std::span<const u8> b, std::unordered_set<std::string>& out) {
    auto part = [](u8 c) { return std::isalnum(c) || c == '_' || c == '$' || c == '.'; };
    for (usize i = 0; i < b.size();) {
        if (!part(b[i])) {
            ++i;
            continue;
        }
        usize start = i;
        while (i < b.size() && part(b[i]))
            ++i;
        while (start < i && (b[start] == '.' || b[start] == '$'))
            ++start;
        std::string n(reinterpret_cast<const char*>(b.data() + start), i - start);
        if (n.size() > 3 && n.find('.') != std::string::npos && n.front() != '.' && n.back() != '.') {
            std::replace(n.begin(), n.end(), '.', '/');
            // Binary data written with writeUTF puts a length before each name, which can read as a letter.
            out.insert(n.substr(1));
            out.insert(std::move(n));
        }
    }
}

void PoolClassNames(std::span<const u8> b, std::vector<std::string>& out) {
    auto u16at = [&](usize i) { return u16(b[i] << 8 | b[i + 1]); };
    if (b.size() < 10)
        return;
    u16 count = u16at(8);
    usize at = 10;
    for (u16 i = 1; i < count && at < b.size(); ++i) {
        u8 tag = b[at];
        switch (tag) {
        case 1: {
            u16 len = u16at(at + 1);
            if (at + 3 + len > b.size())
                return;
            std::string_view s(reinterpret_cast<const char*>(b.data() + at + 3), len);
            at += 3 + len;
            // A dotted name, as reflection and the module system's provider lists spell classes.
            if (s.find('/') == std::string_view::npos) {
                bool dotted = s.size() > 2 && s.find('.') != std::string_view::npos && s.front() != '.' && s.back() != '.';
                for (char ch : s)
                    dotted &= std::isalnum(u8(ch)) || ch == '.' || ch == '_' || ch == '$';
                if (dotted) {
                    std::string n(s);
                    std::replace(n.begin(), n.end(), '.', '/');
                    out.push_back(std::move(n));
                }
                break;
            }
            // A plain internal name, or the L...; types inside a descriptor or signature.
            if (s.find(';') == std::string_view::npos && s.find('(') == std::string_view::npos &&
                s.find(' ') == std::string_view::npos && s[0] != '[') {
                out.emplace_back(s);
                break;
            }
            for (usize p = 0; (p = s.find('L', p)) != std::string_view::npos;) {
                usize end = s.find_first_of(";<", p);
                if (end == std::string_view::npos)
                    break;
                // A wrong guess names no class and is skipped.
                if (p == 0 || std::string_view("([;<>)*+-:^BCDFIJSZV").find(s[p - 1]) != std::string_view::npos)
                    out.emplace_back(s.substr(p + 1, end - p - 1));
                p = end;
            }
            break;
        }
        case 3: case 4: case 9: case 10: case 11: case 12: case 17: case 18:
            at += 5;
            break;
        case 5: case 6:
            at += 9;
            ++i;
            break;
        case 7: case 8: case 16: case 19: case 20:
            at += 3;
            break;
        case 15:
            at += 4;
            break;
        default:
            return;
        }
    }
}

// The modules a module descriptor requires, and the service providers it declares as service and provider internal
// names.
void ModuleInfo(std::span<const u8> b, std::vector<std::string>& required,
                std::vector<std::pair<std::string, std::string>>& out) {
    usize at = 0;
    bool ok = true;
    auto u1 = [&] { return at < b.size() ? b[at++] : (ok = false, u8(0)); };
    auto u2 = [&] { u16 v = u16(u1() << 8); return u16(v | u1()); };
    auto u4 = [&] { u32 v = u32(u2()) << 16; return v | u2(); };
    at = 8;
    u16 count = u2();
    std::vector<std::string_view> utf8(count);
    std::vector<u16> classes(count), modules(count);
    for (u16 i = 1; i < count && ok; ++i) {
        u8 tag = u1();
        switch (tag) {
        case 1: {
            u16 len = u2();
            if (at + len > b.size())
                return;
            utf8[i] = {reinterpret_cast<const char*>(b.data() + at), len};
            at += len;
            break;
        }
        case 7:
            classes[i] = u2();
            break;
        case 19:
            modules[i] = u2();
            break;
        case 3: case 4: case 9: case 10: case 11: case 12: case 17: case 18:
            at += 4;
            break;
        case 5: case 6:
            at += 8;
            ++i;
            break;
        case 8: case 16: case 20:
            at += 2;
            break;
        case 15:
            at += 3;
            break;
        default:
            return;
        }
    }
    auto className = [&](u16 i) { return i < count && classes[i] < count ? std::string(utf8[classes[i]]) : std::string(); };
    at += 6;
    at += usize(u2()) * 2; // interfaces
    for (int members = 0; members < 2 && ok; ++members) {
        u16 n = u2();
        for (u16 i = 0; i < n && ok; ++i) {
            at += 6;
            for (u16 a = u2(); a > 0 && ok; --a) {
                at += 2;
                at += u4();
            }
        }
    }
    for (u16 a = u2(); a > 0 && ok; --a) {
        u16 nameIndex = u2();
        std::string_view name = nameIndex < count ? utf8[nameIndex] : std::string_view();
        u32 len = u4();
        usize end = at + len;
        if (name == "Module") {
            at += 6;
            for (u16 n = u2(); n > 0 && ok; --n) {
                u16 m = u2();
                if (m < count && modules[m] < count)
                    required.emplace_back(utf8[modules[m]]);
                at += 4;
            }
            for (int table = 0; table < 2; ++table)
                for (u16 n = u2(); n > 0 && ok; --n) {
                    at += 4; // exports or opens: package and flags
                    at += usize(u2()) * 2;
                }
            at += usize(u2()) * 2; // uses
            for (u16 n = u2(); n > 0 && ok; --n) {
                std::string service = className(u2());
                for (u16 k = u2(); k > 0 && ok; --k)
                    out.emplace_back(service, className(u2()));
            }
        }
        at = end;
    }
}

} // namespace

using namespace Cli;

int Build(const Args& args) {
    auto start = std::chrono::steady_clock::now();
    SymbolTable symbols;
    ClassPath cp(symbols);
    std::vector<std::string> entries;
    if (!ConfigureClassPath(args, cp, &entries))
        return 1;
    Universe universe(cp, symbols);
    std::string mainName(args.Positionals()[0]);
    std::replace(mainName.begin(), mainName.end(), '.', '/');
    JClass* mainClass = universe.Lookup(mainName);
    if (!mainClass) {
        Diagnostics::Get().Error("main class not found: " + mainName);
        return 1;
    }
    std::string output(args.Get("output", "app.rimg"));

    Analysis::PointsTo pta(universe);
    std::string err;
    if (!pta.AddMain(mainClass, err)) {
        Diagnostics::Get().Error(err);
        return 1;
    }
    pta.AddRuntimeRoots();
    pta.Run();
    std::vector<std::pair<std::string, std::vector<u8>>> proxyFiles;
    // Service providers are found by name: those of a service the program loaded become roots, from the
    // application's service files and from the class library's module descriptors, within the modules it uses.
    {
        std::vector<std::pair<std::string, std::string>> provides;
        std::unordered_map<std::string, std::vector<std::string>> moduleRequires;
        cp.ForEachLibraryModuleInfo([&](std::string_view module, std::span<const u8> bytes) {
            ModuleInfo(bytes, moduleRequires[std::string(module)], provides);
        });
        std::unordered_map<std::string, std::string> moduleOf;
        cp.ForEachLibraryModuleFile([&](std::string_view path, std::string_view module) {
            if (path.ends_with(".class"))
                moduleOf.emplace(path.substr(0, path.size() - 6), module);
        });
        std::unordered_set<std::string> rooted, classNames, named, namedPackages, protocolsRooted;
        std::set<std::string> schemes{"file", "jar", "jrt"};
        std::unordered_set<const JMethod*> scanned;
        cp.ForEachClassName([&](std::string_view n) { classNames.emplace(n); });
        // The application's resources can name classes for reflection, as plugin and service lists. Those under
        // META-INF are read always; others once reachable code names their path.
        std::unordered_map<std::string, std::string> resourceOf;
        cp.ForEachApplicationResource([&](std::string_view path, std::span<const u8> bytes) {
            // Configuration files too, which libraries find by names they build, as logging configurations.
            if (path.starts_with("META-INF/") ||
                (bytes.size() < (64u << 10) && (path.ends_with(".xml") || path.ends_with(".properties"))))
                DottedNames(bytes, named);
            else if (bytes.size() < (1u << 20) && !path.ends_with(".png") && !path.ends_with(".ogg") &&
                     !path.ends_with(".json") && !path.ends_with(".lang"))
                resourceOf.emplace(path.substr(path.rfind('/') + 1), path);
        });
        std::unordered_set<std::string> readResources;
        std::vector<ReachabilityRule> rules = ParseReachability(BuiltinReachability());
        for (std::string_view file : args.List("reflect")) {
            std::ifstream in{std::string(file)};
            if (!in) {
                Diagnostics::Get().Error("cannot read " + std::string(file));
                return 1;
            }
            std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            for (ReachabilityRule& r : ParseReachability(text))
                rules.push_back(std::move(r));
        }
        std::vector<bool> applied(rules.size());
        std::set<std::vector<JClass*>> proxies;
        std::unordered_set<const JMethod*> proxyScanned;
        std::unordered_set<const JClass*> annotationScanned, enumsRooted;
        std::unordered_set<std::string> accessModes;
        std::unordered_set<const JMethod*> varHandleRooted;
        // A proxy class for each interface list the program can ask for; its methods are roots.
        auto addProxy = [&](std::vector<JClass*> interfaces) -> bool {
            if (interfaces.empty() || !proxies.insert(interfaces).second)
                return false;
            std::string error;
            std::vector<u8> file;
            JClass* p = ProxyClass(universe, interfaces, error, &file);
            if (p && !file.empty())
                proxyFiles.emplace_back(std::string(symbols.Str(p->name)) + ".class", std::move(file));
            if (!p) {
                Diagnostics::Get().Warning("proxy class: " + error);
                return false;
            }
            if (std::getenv("RIFT_ROOT_TRACE"))
                std::fprintf(stderr, "[root] proxy %s\n", symbols.Str(p->name).data());
            for (JMethod& m : p->methods)
                pta.AddRoot(&m);
            return true;
        };
        std::unordered_map<std::string, std::vector<std::string>> classesIn;
        for (const std::string& n : classNames)
            if (usize slash = n.rfind('/'); slash != std::string::npos)
                classesIn[n.substr(0, slash)].push_back(n);
        for (bool more = !std::getenv("RIFT_NO_NAMED_ROOTS"); more;) {
            more = false;
            std::unordered_set<std::string> modules{"java.base", "jdk.management", "jdk.zipfs", "jdk.crypto.mscapi",
                                                    "jdk.crypto.ec"};
            std::vector<JClass*> loaded(universe.Classes().begin(), universe.Classes().end());
            for (const auto& m : pta.Methods())
                if (auto it = moduleOf.find(std::string(symbols.Str(m->method->owner->name))); it != moduleOf.end())
                    modules.insert(it->second);
            // The modules those require come along in the executable, so the class library can find them by name.
            for (std::vector<std::string> todo(modules.begin(), modules.end()); !todo.empty();) {
                std::string mod = std::move(todo.back());
                todo.pop_back();
                for (const std::string& r : moduleRequires[mod])
                    if (modules.insert(r).second) {
                        todo.push_back(r);
                        if (std::getenv("RIFT_ROOT_TRACE"))
                            std::fprintf(stderr, "[module] %s requires %s\n", mod.c_str(), r.c_str());
                    }
            }
            auto provide = [&](const std::string& provider) {
                if (auto it = moduleOf.find(provider); it != moduleOf.end() && !modules.contains(it->second))
                    return;
                if (!rooted.insert(provider).second)
                    return;
                if (std::getenv("RIFT_ROOT_TRACE"))
                    std::fprintf(stderr, "[root] provider %s\n", provider.c_str());
                JClass* p = universe.Lookup(provider);
                if (!p)
                    return;
                for (JMethod& m : p->methods) {
                    std::string_view name = symbols.Str(m.name), desc = symbols.Str(m.desc);
                    if ((name == "<init>" && desc == "()V") || (name == "provider" && m.IsStatic() && desc.starts_with("()")))
                        pta.AddRoot(&m), more = true;
                }
            };
            // String constants of reachable code: resource paths it reads, and with RIFT_NAMED_STRINGS, class names
            // (too broad to be the default: it doubles the code).
            static const bool namedStrings = std::getenv("RIFT_NAMED_STRINGS") != nullptr;
            for (const auto& m : pta.Methods()) {
                if (!m->graph || !scanned.insert(m->method).second)
                    continue;
                for (u32 v = 0; v < m->graph->ValueCount(); ++v)
                    if (const HIR::Value& x = m->graph->V(v); x.op == HIR::Op::ConstString) {
                        std::string_view text = symbols.Str(Symbol{u32(x.aux)});
                        // URL schemes the application names: "https://...".
                        if (usize colon = text.find(':'); !cp.IsLibraryClass(m->method->owner->name) && colon != std::string_view::npos && colon > 1 && colon < 12 &&
                            std::all_of(text.begin(), text.begin() + colon,
                                        [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }))
                            if (schemes.emplace(text.substr(0, colon)).second && std::getenv("RIFT_ROOT_TRACE"))
                                std::fprintf(stderr, "[root] scheme %s from %s.%s\n", std::string(text).c_str(),
                                             symbols.Str(m->method->owner->name).data(), symbols.Str(m->method->name).data());
                        if (usize slash = text.rfind('/'); slash != std::string_view::npos && text.size() < 300)
                            if (auto it = resourceOf.find(std::string(text.substr(slash + 1)));
                                it != resourceOf.end() && it->second.ends_with(text.substr(text.front() == '/')) &&
                                readResources.insert(it->second).second) {
                                std::vector<u8> bytes;
                                bool fromLibrary = false;
                                if (cp.Read(it->second, bytes, fromLibrary) && !fromLibrary)
                                    DottedNames(bytes, named);
                                if (std::getenv("RIFT_ROOT_TRACE"))
                                    std::fprintf(stderr, "[root] resource %s\n", it->second.c_str());
                            }
                        if (namedStrings && text.find('.') != std::string_view::npos &&
                            text.find('/') == std::string_view::npos && text.size() < 200) {
                            std::string n(text);
                            std::replace(n.begin(), n.end(), '.', '/');
                            named.insert(std::move(n));
                        }
                    }
            }
            // An application package named in a resource, as plugin packages in a logging configuration, names
            // its annotated classes.
            for (const std::string& n : std::vector<std::string>(named.begin(), named.end())) {
                if (classNames.contains(n) || n.find('/') == std::string::npos || !namedPackages.insert(n).second)
                    continue;
                for (auto& [package, names] : classesIn) {
                    if (package != n && !(package.starts_with(n) && package[n.size()] == '/'))
                        continue;
                    for (const std::string& cn : names) {
                        JClass* c = universe.Lookup(cn);
                        if (c && c->file && !cp.IsLibraryClass(c->name) && !c->file->annotations.empty())
                            named.insert(cn);
                    }
                }
            }
            for (const std::string& n : named) {
                if (!classNames.contains(n) || rooted.contains(n))
                    continue;
                if (auto it = moduleOf.find(n); it != moduleOf.end() && !modules.contains(it->second))
                    continue;
                rooted.insert(n);
                if (std::getenv("RIFT_ROOT_TRACE"))
                    std::fprintf(stderr, "[root] named %s\n", n.c_str());
                // Loading by name initializes the class.
                JClass* r = universe.Lookup(n);
                if (!r)
                    continue;
                for (JMethod& m : r->methods) {
                    std::string_view name = symbols.Str(m.name);
                    if (m.info && m.info->code &&
                        (name == "<clinit>" ||
                         (!r->IsInterface() && (name == "<init>" ? !r->IsAbstract()
                                                                 : m.IsStatic() && !m.info->Extras().annotations.empty()))))
                        pta.AddRoot(&m), more = true;
                }
            }
            // Reachability rules whose trigger has reachable code.
            std::unordered_set<std::string> reachedOwners;
            for (const auto& m : pta.Methods())
                reachedOwners.emplace(symbols.Str(m->method->owner->name));
            for (usize i = 0; i < rules.size(); ++i) {
                const ReachabilityRule& r = rules[i];
                if (applied[i] || r.action == "proxy" || (!r.trigger.empty() && !reachedOwners.contains(r.trigger)))
                    continue;
                applied[i] = true;
                if (r.action == "protocols") {
                    // Protocol handlers are found by the URL's scheme: the class library's own, and those the
                    // program names.
                    applied[i] = false;
                    for (const std::string& scheme : schemes) {
                        std::string base = r.target + "/" + scheme;
                        if (!protocolsRooted.insert(base).second)
                            continue;
                        for (auto& [package, names] : classesIn)
                            if (package == base || package.starts_with(base + "/"))
                                for (const std::string& n : names)
                                    if (JClass* c = universe.Lookup(n); c && !c->IsInterface() && !c->IsAbstract())
                                        for (JMethod& m : c->methods)
                                            if (symbols.Str(m.name) == "<init>" || symbols.Str(m.name) == "<clinit>")
                                                pta.AddRoot(&m), more = true;
                    }
                    continue;
                }
                if (r.action == "services") {
                    // A provider's service table pairs each service type with implementation class names. An
                    // implementation is needed once the program reaches the engine class of its type.
                    applied[i] = false;
                    static const std::unordered_map<std::string, std::string> engines = {
                        {"SSLContext", "javax/net/ssl/SSLContext"},
                        {"TrustManagerFactory", "javax/net/ssl/TrustManagerFactory"},
                        {"KeyManagerFactory", "javax/net/ssl/KeyManagerFactory"},
                        {"Cipher", "javax/crypto/Cipher"},
                        {"Mac", "javax/crypto/Mac"},
                        {"KeyGenerator", "javax/crypto/KeyGenerator"},
                        {"KeyAgreement", "javax/crypto/KeyAgreement"},
                        {"SecretKeyFactory", "javax/crypto/SecretKeyFactory"},
                        {"KEM", "javax/crypto/KEM"},
                        {"KDF", "javax/crypto/KDF"},
                        {"MessageDigest", "java/security/MessageDigest"},
                        {"Signature", "java/security/Signature"},
                        {"KeyPairGenerator", "java/security/KeyPairGenerator"},
                        {"KeyFactory", "java/security/KeyFactory"},
                        {"SecureRandom", "java/security/SecureRandom"},
                        {"KeyStore", "java/security/KeyStore"},
                        {"AlgorithmParameters", "java/security/AlgorithmParameters"},
                        {"AlgorithmParameterGenerator", "java/security/AlgorithmParameterGenerator"},
                        {"CertificateFactory", "java/security/cert/CertificateFactory"},
                        {"CertPathBuilder", "java/security/cert/CertPathBuilder"},
                        {"CertPathValidator", "java/security/cert/CertPathValidator"},
                        {"CertStore", "java/security/cert/CertStore"},
                        {"Policy", "java/security/Policy"},
                        {"Configuration", "javax/security/auth/login/Configuration"},
                        {"SaslClientFactory", "javax/security/sasl/Sasl"},
                        {"SaslServerFactory", "javax/security/sasl/Sasl"},
                        {"GssApiMechanism", "org/ietf/jgss/GSSManager"},
                        {"TransformService", "javax/xml/crypto/dsig/TransformService"},
                        {"XMLSignatureFactory", "javax/xml/crypto/dsig/XMLSignatureFactory"},
                        {"KeyInfoFactory", "javax/xml/crypto/dsig/keyinfo/KeyInfoFactory"},
                    };
                    JClass* pc = universe.Lookup(r.target);
                    if (!pc || !pc->file)
                        continue;
                    std::vector<JClass*> owners{pc};
                    for (JClass* k : universe.Classes())
                        if (!k->IsArray() && symbols.Str(k->name).starts_with(r.target + "$"))
                            owners.push_back(k);
                    for (JClass* k : owners) {
                        if (!k->file)
                            continue;
                        const ConstantPool& pool = k->file->pool;
                        for (const MethodInfo& mi : k->file->methods) {
                            if (!mi.code)
                                continue;
                            std::span<const u8> code = mi.code->bytecode;
                            const std::string* engine = nullptr;
                            for (u32 pc2 = 0; pc2 < code.size();) {
                                u8 op = code[pc2];
                                u16 index = op == 0x12 && pc2 + 1 < code.size() ? code[pc2 + 1]
                                            : op == 0x13 && pc2 + 2 < code.size() ? u16(code[pc2 + 1] << 8 | code[pc2 + 2])
                                                                                  : 0;
                                if (index && pool.Tag(index) == CpTag::String) {
                                    std::string text(symbols.Str(pool.String(index)));
                                    if (auto e = engines.find(text); e != engines.end()) {
                                        engine = &e->second;
                                    } else if (engine && text.find('.') != std::string::npos) {
                                        std::replace(text.begin(), text.end(), '.', '/');
                                        if (classNames.contains(text) && reachedOwners.contains(*engine) &&
                                            named.insert(text).second) {
                                            more = true;
                                            if (std::getenv("RIFT_ROOT_TRACE"))
                                                std::fprintf(stderr, "[root] service %s %s\n", engine->c_str(), text.c_str());
                                        }
                                    }
                                }
                                u32 len = InstructionLength(code.data(), pc2, u32(code.size()));
                                if (!len)
                                    break;
                                pc2 += len;
                            }
                        }
                    }
                    continue;
                }
                if (r.action == "strings") {
                    std::vector<u8> bytes;
                    bool fromLibrary = false;
                    if (cp.Read(r.target + ".class", bytes, fromLibrary))
                        DottedNames(bytes, named), more = true;
                    if (std::getenv("RIFT_ROOT_TRACE"))
                        std::fprintf(stderr, "[root] strings %s\n", r.target.c_str());
                    continue;
                }
                std::vector<std::string> targets;
                bool recursive = r.target.ends_with("/*");
                std::string base = recursive ? r.target.substr(0, r.target.size() - 2) : r.target;
                if (r.action != "package" && classNames.contains(base)) {
                    targets.push_back(base);
                } else {
                    for (auto& [package, names] : classesIn)
                        if (package == base || (recursive && package.starts_with(base + "/")))
                            targets.insert(targets.end(), names.begin(), names.end());
                }
                for (const std::string& n : targets) {
                    if (auto it = moduleOf.find(n); it != moduleOf.end() && !modules.contains(it->second))
                        continue;
                    JClass* c = universe.Lookup(n);
                    if (!c)
                        continue;
                    if (std::getenv("RIFT_ROOT_TRACE"))
                        std::fprintf(stderr, "[root] rule %s %s\n", r.action.c_str(), n.c_str());
                    for (JMethod& m : c->methods) {
                        std::string_view name = symbols.Str(m.name);
                        if (!m.info || !m.info->code)
                            continue;
                        bool ctor = name == "<init>";
                        bool take = name == "<clinit>" ? true
                                    : c->IsInterface() ? r.action == "methods" && m.IsStatic()
                                    : r.action == "methods" ? !(ctor && c->IsAbstract())
                                    : r.action == "statics" ? m.IsStatic()
                                                            : ctor && !c->IsAbstract();
                        if (take)
                            pta.AddRoot(&m), more = true;
                    }
                }
            }
            // Dynamic proxies: constant interface lists at the proxy factory's call sites, the annotations the
            // application's reachable classes carry once annotations are read, and proxy rules.
            for (const auto& m : pta.Methods()) {
                if (!m->graph || !proxyScanned.insert(m->method).second)
                    continue;
                const HIR::Graph& G = *m->graph;
                bool application = !cp.IsLibraryClass(m->method->owner->name);
                for (u32 v = 0; v < G.ValueCount(); ++v) {
                    const HIR::Value& x = G.V(v);
                    // A class literal application code hands to a method taking a Class may be instantiated by
                    // reflection, as plugin and driver registries do.
                    if (application && (x.op == HIR::Op::InvokeStatic || x.op == HIR::Op::InvokeVirtual ||
                                        x.op == HIR::Op::InvokeInterface || x.op == HIR::Op::InvokeSpecial)) {
                        const JMethod* callee = x.Ptr<JMethod>();
                        u32 k = callee->IsStatic() ? 0 : 1;
                        MethodDescIterator it(symbols.Str(callee->desc));
                        for (TypeDesc t; it.Next(t); ++k)
                            if (k < x.operandCount && t.text == "Ljava/lang/Class;")
                                if (const HIR::Value& a = G.V(G.Operand(v, k)); a.op == HIR::Op::ConstClass)
                                    if (named.insert(std::string(symbols.Str(a.Ptr<JClass>()->name))).second)
                                        more = true;
                    }
                    // A VarHandle access runs the same-named static method of the handle's implementation class.
                    if (x.op == HIR::Op::InvokeHandle &&
                        symbols.Str(x.Ptr<JMethod>()->owner->name) == "java/lang/invoke/VarHandle")
                        if (accessModes.insert(std::string(symbols.Str(x.Ptr<JMethod>()->name))).second)
                            more = true;
                    if (x.op != HIR::Op::InvokeStatic || x.operandCount < 2)
                        continue;
                    const JMethod* target = x.Ptr<JMethod>();
                    std::string_view tname = symbols.Str(target->name);
                    if (symbols.Str(target->owner->name) != "java/lang/reflect/Proxy" ||
                        (tname != "newProxyInstance" && tname != "getProxyClass"))
                        continue;
                    HIR::ValueId array = G.Operand(v, 1);
                    std::vector<JClass*> list;
                    for (u32 s = 0; s < G.ValueCount(); ++s) {
                        const HIR::Value& st = G.V(s);
                        if (st.op != HIR::Op::ArrayStore || G.Operand(s, 0) != array)
                            continue;
                        const HIR::Value& index = G.V(G.Operand(s, 1));
                        const HIR::Value& value = G.V(G.Operand(s, 2));
                        if (index.op != HIR::Op::Const || value.op != HIR::Op::ConstClass)
                            continue;
                        usize at = usize(index.aux);
                        if (list.size() <= at)
                            list.resize(at + 1, nullptr);
                        list[at] = value.Ptr<JClass>();
                    }
                    if (!list.empty() && std::find(list.begin(), list.end(), nullptr) == list.end())
                        more |= addProxy(list);
                }
            }
            // JNA binds each native library interface through a proxy.
            if (reachedOwners.contains("com/sun/jna/Library$Handler"))
                if (JClass* library = universe.Loaded("com/sun/jna/Library"))
                    for (JClass* c : std::vector<JClass*>(universe.Classes().begin(), universe.Classes().end()))
                        if (c != library && c->IsInterface() && universe.IsAssignable(c, library))
                            more |= addProxy({c});
            if (reachedOwners.contains("sun/reflect/annotation/AnnotationParser")) {
                // Annotation types, then the annotations on those types themselves, such as @Retention.
                std::vector<JClass*> todo;
                for (const auto& m : pta.Methods())
                    todo.push_back(m->method->owner);
                while (!todo.empty()) {
                    JClass* c = todo.back();
                    todo.pop_back();
                    if (!c->file || !annotationScanned.insert(c).second)
                        continue;
                    std::vector<Symbol> types;
                    AnnotationTypes(*c, c->file->annotations, types);
                    for (const MethodInfo& mi : c->file->methods) {
                        AnnotationTypes(*c, mi.Extras().annotations, types);
                        AnnotationTypes(*c, mi.Extras().parameterAnnotations, types, true);
                    }
                    for (const FieldInfo& fi : c->file->fields)
                        AnnotationTypes(*c, fi.annotations, types);
                    for (Symbol t : types) {
                        std::string_view d = symbols.Str(t);
                        if (d.size() < 3 || d.front() != 'L')
                            continue;
                        if (JClass* a = universe.Lookup(d.substr(1, d.size() - 2)); a && a->IsInterface()) {
                            more |= addProxy({a});
                            todo.push_back(a);
                        }
                    }
                }
            }
            for (const ReachabilityRule& r : rules)
                if (r.action == "proxy" && (r.trigger.empty() || reachedOwners.contains(r.trigger))) {
                    std::vector<JClass*> list;
                    for (usize at = 0; at <= r.target.size();) {
                        usize comma = std::min(r.target.find(',', at), r.target.size());
                        if (JClass* i = universe.Lookup(r.target.substr(at, comma - at)))
                            list.push_back(i);
                        at = comma + 1;
                    }
                    more |= addProxy(list);
                }
            for (JClass* k : pta.Instantiated()) {
                std::string_view n = symbols.Str(k->name);
                if (!n.starts_with("java/lang/invoke/VarHandle"))
                    continue;
                for (JClass* c = k; c && symbols.Str(c->name) != "java/lang/invoke/VarHandle"; c = c->super)
                    for (JMethod& m : c->methods)
                        if (m.IsStatic() && m.info && m.info->code && accessModes.contains(std::string(symbols.Str(m.name))) &&
                            varHandleRooted.insert(&m).second)
                            pta.AddRoot(&m), more = true;
            }
            // Enum constants are read through values() by reflection, as EnumSet and valueOf do.
            for (JClass* k : pta.Instantiated())
                for (JClass* c = k; c && c->super; c = c->super)
                    if (symbols.Str(c->super->name) == "java/lang/Enum" && enumsRooted.insert(c).second)
                    for (JMethod& m : c->methods)
                        if (m.IsStatic() && symbols.Str(m.name) == "values" && m.info && m.info->code)
                            pta.AddRoot(&m), more = true;
            if (universe.Loaded("java/util/ServiceLoader"))
                for (auto& [service, provider] : provides)
                    if (universe.Loaded(service))
                        provide(provider);
            for (JClass* c : loaded) {
                if (c->IsArray() || c->isPrimitive || !(c->IsInterface() || c->IsAbstract()))
                    continue;
                std::string file(symbols.Str(c->name));
                std::replace(file.begin(), file.end(), '/', '.');
                std::vector<u8> bytes;
                bool fromLibrary = false;
                if (!cp.Read("META-INF/services/" + file, bytes, fromLibrary) || fromLibrary)
                    continue;
                std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                for (usize at = 0; at < text.size();) {
                    usize end = std::min(text.find('\n', at), text.size());
                    std::string_view line = text.substr(at, end - at);
                    at = end + 1;
                    line = line.substr(0, line.find('#'));
                    while (!line.empty() && std::isspace(u8(line.back())))
                        line.remove_suffix(1);
                    while (!line.empty() && std::isspace(u8(line.front())))
                        line.remove_prefix(1);
                    if (line.empty())
                        continue;
                    std::string provider(line);
                    std::replace(provider.begin(), provider.end(), '.', '/');
                    provide(provider);
                }
            }
            if (more)
                pta.Run();
        }
    }
    if (const char* why = std::getenv("RIFT_WHY"))
        for (const auto& rm : pta.Methods()) {
            std::string n = std::string(symbols.Str(rm->method->owner->name)) + "." + std::string(symbols.Str(rm->method->name));
            if (n != why)
                continue;
            for (JMethod* m = rm->method; m; m = pta.ReachedFrom(m))
                std::fprintf(stderr, "[why] %s.%s%s\n", symbols.Str(m->owner->name).data(), symbols.Str(m->name).data(),
                             symbols.Str(m->desc).data());
            break;
        }
    if (const char* dump = std::getenv("RIFT_PTA_DUMP"))
        for (const auto& rm : pta.Methods()) {
            std::string owner(symbols.Str(rm->method->owner->name));
            if (!rm->graph || (owner + "." + std::string(symbols.Str(rm->method->name))).find(dump) == std::string::npos)
                continue;
            const HIR::Graph& G = *rm->graph;
            for (HIR::ValueId v = 0; v < G.ValueCount(); ++v) {
                const HIR::Value& x = G.V(v);
                if (!HIR::IsInvoke(x.op) || !x.operandCount)
                    continue;
                auto types = pta.TypesOf(*rm, G.Operand(v, 0));
                std::fprintf(stderr, "[pta] %s.%s -> %s.%s receivers=%zu:", owner.c_str(),
                             symbols.Str(rm->method->name).data(), symbols.Str(x.Ptr<JMethod>()->owner->name).data(),
                             symbols.Str(x.Ptr<JMethod>()->name).data(), types.size());
                for (usize i = 0; i < types.size() && i < 6; ++i)
                    std::fprintf(stderr, " %s", (types[i] & 0x80000000u) ? "<class>"
                                                 : symbols.Str(universe.Classes()[types[i]]->name).data());
                std::fprintf(stderr, "\n");
            }
        }
    std::vector<JMethod*> methods;
    for (const auto& m : pta.Methods())
        // Static initializers too: the executable has no interpreter.
        if (m->method->info && m->method->info->code && !m->method->IsNative() && !m->method->IsAbstract() &&
            !m->neverRuns)
            methods.push_back(m->method);
    if (std::getenv("RIFT_ROOT_TRACE"))
        for (JMethod* m : methods)
            std::fprintf(stderr, "[m] %s.%s\n", symbols.Str(m->owner->name).data(), symbols.Str(m->name).data());
    std::vector<JClass*> instantiated(pta.Instantiated().begin(), pta.Instantiated().end());
    // Methods a training run reached that the analysis does not see, such as reflective calls.
    std::unordered_set<JMethod*> chosen(methods.begin(), methods.end());
    for (std::string_view file : args.List("methods")) {
        std::ifstream in{std::string(file)};
        if (!in) {
            Diagnostics::Get().Error("cannot read " + std::string(file));
            return 1;
        }
        for (std::string line; std::getline(in, line);) {
            usize paren = line.find('(');
            usize dot = line.rfind('.', paren);
            if (paren == std::string::npos || dot == std::string::npos)
                continue;
            JClass* c = universe.Lookup(std::string_view(line).substr(0, dot));
            JMethod* m = c ? c->DeclaredMethod(symbols.Intern(std::string_view(line).substr(dot + 1, paren - dot - 1)),
                                               symbols.Intern(std::string_view(line).substr(paren)))
                           : nullptr;
            if (m && m->info && m->info->code && !m->IsNative() && !m->IsAbstract() &&
                symbols.Str(m->name) != "<clinit>" && chosen.insert(m).second)
                methods.push_back(m);
        }
    }

    Runtime::Vm vm(universe, cp, entries);
    return vm.RunTask([&](Runtime::VmThread& t) {
        // Every class the program can instantiate is loaded first, so class hierarchy facts the compiler uses
        // cover the whole program.
        for (JClass* c : instantiated)
            vm.Class(c);
        Runtime::Jit& jit = vm.Interp().GetJit();
        Runtime::Image image;
        u32 failed = 0;
        Progress progress;
        Task* task = progress.Add("Compiling", u32(methods.size()), "methods");
        for (JMethod* m : methods) {
            task->Advance();
            if (!vm.Class(m->owner))
                continue;
            Runtime::ImageMethod im;
            std::string why;
            static const bool trace = std::getenv("RIFT_AOT_TRACE") != nullptr;
            if (trace)
                std::fprintf(stderr, "[aot] %s.%s%s\n", std::string(symbols.Str(m->owner->name)).c_str(),
                             std::string(symbols.Str(m->name)).c_str(), std::string(symbols.Str(m->desc)).c_str());
            if (jit.CompileForImage(t, m, im, why))
                image.methods.push_back(std::move(im));
            else if (++failed; std::getenv("RIFT_AOT_FAILURES"))
                std::fprintf(stderr, "%s.%s%s: %s\n", std::string(symbols.Str(m->owner->name)).c_str(),
                             std::string(symbols.Str(m->name)).c_str(), std::string(symbols.Str(m->desc)).c_str(), why.c_str());
            t.exception = nullptr;
        }
        task->Finish(std::format("{} compiled, {} left to the interpreter", image.methods.size(), failed));
        progress.Stop();
        std::vector<u8> bytes;
        usize compiledCount = image.methods.size();
        bool exe = output.ends_with(".exe");
        if (!exe || std::getenv("RIFT_IMAGE_STATS"))
            bytes = image.Serialize();
        if (exe) {
            Bundle b;
            b.mainClass = mainName;
            b.defines.assign(args.List("define").begin(), args.List("define").end());
            b.arguments.assign(args.Rest().begin(), args.Rest().end());
            for (const std::string& e : entries) {
                std::error_code ec;
                std::vector<u8> data;
                if (std::filesystem::is_directory(e, ec)) {
                    data = JarOfDirectory(e);
                } else {
                    std::ifstream in(e, std::ios::binary);
                    data.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
                }
                b.jars.push_back({std::filesystem::path(e).filename().string(), std::move(data)});
            }
            // Proxy classes made at build time load by name like any application class.
            if (!proxyFiles.empty())
                b.jars.push_back({"rift-proxies.jar", JarOf(proxyFiles)});
            // The class library classes the program was built against travel with it, so it runs without a JDK.
            // That is every class library class the program loaded, and the closure of the classes their constant
            // pools name, which covers annotation types and classes found by name in the library itself.
            std::vector<std::pair<std::string, std::vector<u8>>> library;
            std::unordered_set<std::string> seen, packages, subpackages, kept;
            std::unordered_map<std::string, std::vector<std::string>> byPackage, resources;
            cp.ForEachLibraryFile([&](std::string_view n) {
                usize slash = n.rfind('/');
                if (slash == std::string_view::npos)
                    return;
                if (n.ends_with(".class"))
                    byPackage[std::string(n.substr(0, slash))].emplace_back(n.substr(0, n.size() - 6));
                else
                    resources[std::string(n.substr(0, slash))].emplace_back(n);
            });
            std::vector<std::string> work;
            for (JClass* c : universe.Classes())
                if (!c->IsArray() && !c->isPrimitive && cp.IsLibraryClass(c->name))
                    work.emplace_back(symbols.Str(c->name));
            // The closure stays inside the modules of the classes the program loaded.
            std::unordered_map<std::string, std::string> moduleOf;
            cp.ForEachLibraryModuleFile([&](std::string_view path, std::string_view module) {
                if (path.ends_with(".class"))
                    moduleOf.emplace(path.substr(0, path.size() - 6), module);
            });
            std::unordered_set<std::string> usedModules{"java.base"};
            for (const std::string& n : work)
                if (auto it = moduleOf.find(n); it != moduleOf.end())
                    usedModules.insert(it->second);
            // The class library finds some classes by names it computes: root locale data, protocol handlers,
            // charsets and security providers. Each family comes whole.
            for (const char* family : {"sun/text/resources", "sun/util/resources", "sun/net/www/protocol/",
                                       "sun/nio/cs", "sun/security/provider", "sun/security/ssl", "sun/security/rsa",
                                       "sun/security/ec", "com/sun/crypto/provider"})
                for (auto& [package, names] : byPackage) {
                    std::string_view f(family);
                    bool member = f.ends_with('/') ? package.starts_with(f)
                                                   : package == f || (package.starts_with(f) && package[f.size()] == '/' &&
                                                                      package.find("/ext", f.size()) == std::string::npos);
                    if (member)
                        for (const std::string& n : names)
                            work.push_back(n);
                }
            std::vector<std::pair<std::string, std::string>> provides;
            std::unordered_map<std::string, std::vector<std::string>> requiresOf;
            cp.ForEachLibraryModuleInfo([&](std::string_view module, std::span<const u8> bytes) {
                ModuleInfo(bytes, requiresOf[std::string(module)], provides);
            });
            // A module brings the modules it requires into the module graph, and with them their providers.
            auto requireAll = [&] {
                std::vector<std::string> todo(usedModules.begin(), usedModules.end());
                while (!todo.empty()) {
                    std::string m = std::move(todo.back());
                    todo.pop_back();
                    for (const std::string& r : requiresOf[m])
                        if (usedModules.insert(r).second)
                            todo.push_back(r);
                }
            };
            requireAll();
            for (bool more = true; more;) {
            while (!work.empty()) {
                std::string name = std::move(work.back());
                work.pop_back();
                if (!seen.insert(name).second)
                    continue;
                if (auto it = moduleOf.find(name); it != moduleOf.end() && !usedModules.contains(it->second))
                    continue;
                std::vector<u8> data;
                bool isLibrary = false;
                if (!cp.Read(name + ".class", data, isLibrary) || !isLibrary)
                    continue;
                PoolClassNames(data, work);
                kept.insert(name);
                library.emplace_back(name + ".class", std::move(data));
                // Classes found by computed names, such as locale data and providers, live beside the ones named.
                if (usize slash = name.rfind('/'); slash != std::string::npos && packages.insert(name.substr(0, slash)).second) {
                    std::string package = name.substr(0, slash);
                    for (const std::string& sibling : byPackage[package])
                        work.push_back(sibling);
                    // And those one package down, such as the root locale data beside the classes that load it.
                    if (!subpackages.contains(package))
                        for (auto& [other, names] : byPackage)
                            if (other.size() > package.size() && other.starts_with(package) &&
                                other[package.size()] == '/' && other.find('/', package.size() + 1) == std::string::npos &&
                                subpackages.insert(other).second)
                                for (const std::string& n : names)
                                    work.push_back(n);
                    for (const std::string& file : resources[package]) {
                        std::vector<u8> bytes;
                        bool fromLibrary = false;
                        if (cp.Read(file, bytes, fromLibrary) && fromLibrary)
                            library.emplace_back(file, std::move(bytes));
                    }
                }
            }
            // A bundled service brings the providers the library's modules declare for it, with their modules.
            more = false;
            // Providers in modules the program does not use otherwise come only from a few platform modules; tools,
            // extra locales and charsets, and optional security providers stay out.
            static const std::unordered_set<std::string> providerModules{"jdk.management", "jdk.zipfs",
                                                                         "jdk.crypto.mscapi", "jdk.crypto.ec"};
            for (auto& [service, provider] : provides)
                if (kept.contains(service) && !kept.contains(provider) && !provider.empty()) {
                    auto it = moduleOf.find(provider);
                    if (it != moduleOf.end() && !usedModules.contains(it->second) && !providerModules.contains(it->second))
                        continue;
                    if (it != moduleOf.end() && usedModules.insert(it->second).second) {
                        requireAll();
                        // The new module's classes the closure passed over before are wanted now.
                        for (const std::string& n : seen)
                            if (!kept.contains(n))
                                work.push_back(n);
                        seen = kept;
                    }
                    seen.erase(provider);
                    work.push_back(provider);
                    more = true;
                }
            }
            if (std::getenv("RIFT_IMAGE_STATS"))
                std::fprintf(stderr, "library: %zu classes\n", library.size());
            b.jars.push_back({LibraryJarName, JarOf(library)});
            // The boot module graph holds only the bundled modules, so the library never looks for the rest.
            std::string limit;
            for (const std::string& m : usedModules)
                limit += (limit.empty() ? "" : ",") + m;
            b.defines.push_back("jdk.module.limitmods=" + limit);
            // The class library's own files outside its classes: settings, time zones, certificates and fonts.
            if (std::string lib = AutoDetectJdk(); !lib.empty() && lib.ends_with("/lib/modules")) {
                namespace fs = std::filesystem;
                fs::path home = fs::path(lib).parent_path().parent_path();
                std::vector<std::pair<std::string, std::vector<u8>>> files;
                std::error_code ec;
                auto add = [&](const fs::path& p) {
                    std::ifstream in(p, std::ios::binary);
                    files.emplace_back(fs::relative(p, home, ec).generic_string(),
                                       std::vector<u8>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
                };
                for (const char* dir : {"conf", "lib/security"})
                    for (auto it = fs::recursive_directory_iterator(home / dir, ec); !ec && it != fs::recursive_directory_iterator(); ++it)
                        if (it->is_regular_file())
                            add(it->path());
                for (const char* file : {"lib/tzdb.dat", "lib/tzmappings", "lib/fontconfig.bfc", "lib/psfontj2d.properties"})
                    if (fs::is_regular_file(home / file, ec))
                        add(home / file);
                // The module image the class library reads its own resources from: those of every module the
                // bundled classes come from.
                u32 version = 1u << 16;
                if (std::ifstream real(lib, std::ios::binary); real) {
                    u32 head[2] = {};
                    real.read(reinterpret_cast<char*>(head), sizeof head);
                    if (head[0] == 0xCAFEDADAu)
                        version = head[1];
                }
                std::unordered_set<std::string> bundled, modules;
                for (const auto& [file, bytes] : library)
                    bundled.insert(file);
                std::vector<std::pair<std::string, std::string>> moduleFiles;
                cp.ForEachLibraryModuleFile([&](std::string_view path, std::string_view module) {
                    if (bundled.contains(std::string(path)))
                        modules.emplace(module);
                    if (!path.ends_with(".class"))
                        moduleFiles.emplace_back(module, path);
                });
                std::vector<JImageEntry> imageEntries;
                for (auto& [module, path] : moduleFiles) {
                    std::vector<u8> bytes;
                    bool fromLibrary = false;
                    if (modules.contains(module) && cp.Read(path, bytes, fromLibrary) && fromLibrary)
                        imageEntries.push_back({module, path, std::move(bytes)});
                }
                std::vector<u8> image = WriteJImage(version, imageEntries);
                if (std::getenv("RIFT_IMAGE_STATS"))
                    std::fprintf(stderr, "home: %zu modules, %zu resources, image %zu KiB\n", modules.size(),
                                 imageEntries.size(), image.size() >> 10);
                files.emplace_back("lib/modules", std::move(image));
                b.jars.push_back({HomeJarName, JarOf(files)});
            }
            Link::Linker linker;
            std::string why;
            if (!linker.Layout(image, why)) {
                Diagnostics::Get().Error(why);
                return 1;
            }
            if (std::getenv("RIFT_IMAGE_STATS"))
                std::fprintf(stderr, "linked: text %.1f MiB, %u table slots, metadata %.1f MiB\n",
                             linker.text.size() / 1048576.0, linker.slotCount, linker.metadata.size() / 1048576.0);
            compiledCount = image.methods.size();
            image.methods.clear();
            b.image = std::move(linker.metadata);
            bytes = b.Serialize();
            if (!WriteLinkedExecutable(output, linker, bytes, why)) {
                Diagnostics::Get().Error(why);
                return 1;
            }
        } else {
            std::ofstream out(output, std::ios::binary);
            out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
            if (!out) {
                Diagnostics::Get().Error("cannot write " + output);
                return 1;
            }
        }
        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::error_code sizeError;
        usize written = usize(std::filesystem::file_size(output, sizeError));
        std::printf("%s: %zu methods, %zu KiB in %.1f s\n", output.c_str(), compiledCount, written / 1024,
                    secs);
        return 0;
    });
}

} // namespace Rift::Driver
