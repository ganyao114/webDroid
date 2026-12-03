namespace {

using interp::Object;
using interp::Runtime;
using interp::Value;
using interp::Values;

Value CallBootStatic(Runtime& vm, const char* type, const char* name, const char* signature,
                     Values args = {}) {
    auto& cls = vm.linker.Resolve(type);
    auto& method = vm.linker.FindMethod(cls, name, signature, true);
    return vm.Invoke(method, nullptr, args);
}

void AddBootVirtual(interp::ClassLinker& linker, interp::Class& type, const char* name,
                    const char* signature, uint32_t flags, interp::Builtin implementation) {
    auto& method = linker.AddMethod(type, name, signature, flags, std::move(implementation));
    const std::string_view key = type.methods.find(interp::MemberKey(name, signature))->first;
    const auto position = std::ranges::lower_bound(type.vtable, key, {}, &interp::Class::VirtualEntry::first);
    // Boot classes are already linked. Use named dispatch to preserve existing slots.
    type.vtable.emplace(position, key, &method);
}

void RegisterParcelFileDescriptor(interp::Vm& vm, interp::ClassLinker& linker) {
    if (!vm.HasClass("Landroid/os/ParcelFileDescriptor$AutoCloseInputStream;")) return;
    auto& type = linker.Resolve("Landroid/os/ParcelFileDescriptor;");
    const auto& descriptor = linker.FindField(type, "descriptor", "Ljava/io/FileDescriptor;", false);
    AddBootVirtual(linker, type, "getFileDescriptor", "()Ljava/io/FileDescriptor;", art::kAccPublic,
        [&descriptor](Runtime&, Object* object, Values) { return object->fields[descriptor.slot]; });
    // The guest descriptor has no secondary pipe carrying close errors.
    AddBootVirtual(linker, type, "canDetectErrors", "()Z", art::kAccPublic,
        [](Runtime&, Object*, Values) { return Value::Int(false); });
    AddBootVirtual(linker, type, "checkError", "()V", art::kAccPublic,
        [](Runtime&, Object*, Values) { return Value{}; });
}

void RegisterClassLoaderResources(interp::Vm& vm, interp::ClassLinker& linker) {
    constexpr auto delegate = "Ldalvik/system/DelegateLastClassLoader;";
    if (!vm.HasClass(delegate)) return;
    auto& loader = linker.Resolve("Ljava/lang/ClassLoader;");
    const interp::Builtin resources = [delegate](Runtime& rt, Object*, Values args) {
        interp::RootScope roots(rt);
        const auto found = rt.system_properties.find("java.class.path");
        const auto path = roots.Hold(interp::StringValue(rt, found == rt.system_properties.end()
            ? std::string_view{} : std::string_view(found->second)));
        return CallBootStatic(rt, delegate, "findResourcesOnPath",
            "(Ljava/lang/String;Ljava/lang/String;)Ljava/util/Enumeration;", std::array{path, args[0]});
    };
    AddBootVirtual(linker, loader, "getResources", "(Ljava/lang/String;)Ljava/util/Enumeration;", art::kAccPublic, resources);
    AddBootVirtual(linker, loader, "getResource", "(Ljava/lang/String;)Ljava/net/URL;", art::kAccPublic,
        [resources](Runtime& rt, Object* object, Values args) {
            interp::RootScope roots(rt);
            const auto found = roots.Hold(resources(rt, object, args));
            if (!interp::CallVirtual(rt, found.ref(), "hasMoreElements", "()Z").i()) return Value{};
            return interp::CallVirtual(rt, found.ref(), "nextElement", "()Ljava/lang/Object;");
        });
}

constexpr auto kLocale = "Ljava/util/Locale;";
constexpr auto kLocaleExtensions = "Lsun/util/locale/LocaleExtensions;";
constexpr auto kLocaleBase = "Lsun/util/locale/BaseLocale;";
struct BuiltLocale {
    std::u16string tag;
    jobject extensions;
};

void RegisterLocaleBuilder(interp::Vm& vm, interp::ClassLinker& linker) {
    if (!vm.HasClass("Ljava/util/Locale$Builder;")) return;
    auto& locale = linker.Resolve(kLocale);
    struct Component { const char* field; const char* getter; };
    constexpr std::array names{Component{"language", "getLanguage"}, Component{"script", "getScript"},
                               Component{"country", "getRegion"}, Component{"variant", "getVariant"}};
    std::array<uint32_t, names.size()> slots{};
    for (size_t i = 0; i < names.size(); ++i)
        slots[i] = linker.FindField(locale, names[i].field, "Ljava/lang/String;", false).slot;

    using BuiltLocales = std::unordered_map<Object*, BuiltLocale>;
    auto locales = std::make_shared<BuiltLocales>();
    const auto extensions_of = [locales](Object* object) {
        const auto found = locales->find(object);
        return found == locales->end() ? nullptr : interp::JniBridge::Read(found->second.extensions);
    };
    linker.AddMethod(locale, "getInstance", "(Lsun/util/locale/BaseLocale;Lsun/util/locale/LocaleExtensions;)Ljava/util/Locale;",
        art::kAccStatic, [&locale, locales, names, slots](Runtime& rt, Object*, Values args) {
            interp::RootScope roots(rt);
            auto* object = roots.Hold(rt.heap.Allocate(rt, locale));
            for (size_t i = 0; i < names.size(); ++i) {
                const auto value = interp::CallVirtual(rt, args[0].ref(), names[i].getter, "()Ljava/lang/String;");
                object->SetField(slots[i], value);
            }
            const auto language_tag = roots.Hold(CallBootStatic(rt, "Lsun/util/locale/LanguageTag;", "parseLocale",
                "(Lsun/util/locale/BaseLocale;Lsun/util/locale/LocaleExtensions;)Lsun/util/locale/LanguageTag;", args));
            auto tag = interp::JavaText(rt, language_tag.ref());
            auto* jni = rt.jni.get();
            const auto extensions = jni->Global(args[1].ref());
            auto release = [store = std::weak_ptr(locales), jni, extensions](void* key) {
                if (auto live = store.lock()) live->erase(static_cast<Object*>(key));
                jni->DeleteGlobal(extensions);
            };
            auto allocation = std::shared_ptr<void>(object, std::move(release));
            locales->emplace(object, BuiltLocale{std::move(tag), extensions});
            const auto owner = jni->Local(object);
            jni->RetainNativePeer(owner, std::move(allocation));
            jni->DeleteLocal(owner);
            return Value::Ref(object);
        });
    AddBootVirtual(linker, locale, "getLocaleExtensions", "()Lsun/util/locale/LocaleExtensions;", 0,
        [extensions_of](Runtime&, Object* object, Values) { return Value::Ref(extensions_of(object)); });
    AddBootVirtual(linker, locale, "hasExtensions", "()Z", art::kAccPublic,
        [extensions_of](Runtime&, Object* object, Values) { return Value::Int(extensions_of(object) != nullptr); });

    auto& tag = linker.FindMethod(locale, "toLanguageTag", "()Ljava/lang/String;", false);
    tag.builtin = [locales, original = std::move(tag.builtin)](Runtime& rt, Object* object, Values args) {
        const auto found = locales->find(object);
        return found == locales->end() ? original(rt, object, args) : interp::StringValue(rt, found->second.tag);
    };
    auto& equals = linker.FindMethod(locale, "equals", "(Ljava/lang/Object;)Z", false);
    equals.builtin = [extensions_of, original = std::move(equals.builtin)](Runtime& rt, Object* object, Values args) {
        return Value::Int(original(rt, object, args).i() &&
            interp::JavaEquals(rt, extensions_of(object), extensions_of(args[0].ref())));
    };
    auto& hash = linker.FindMethod(locale, "hashCode", "()I", false);
    hash.builtin = [extensions_of, original = std::move(hash.builtin)](Runtime& rt, Object* object, Values args) {
        const auto base = original(rt, object, args).i();
        auto* extensions = extensions_of(object);
        return extensions ? Value::Int(base ^ interp::CallVirtual(rt, extensions, "hashCode", "()I").i()) : Value::Int(base);
    };
    for (auto [api, getter] : std::array{std::pair{"getExtensionKeys", "getKeys"},
            std::pair{"getUnicodeLocaleAttributes", "getUnicodeLocaleAttributes"},
            std::pair{"getUnicodeLocaleKeys", "getUnicodeLocaleKeys"}}) {
        AddBootVirtual(linker, locale, api, "()Ljava/util/Set;", art::kAccPublic,
            [extensions_of, getter](Runtime& rt, Object* object, Values) {
                if (auto* extensions = extensions_of(object))
                    return interp::CallVirtual(rt, extensions, getter, "()Ljava/util/Set;");
                return CallBootStatic(rt, "Ljava/util/Collections;", "emptySet", "()Ljava/util/Set;");
            });
    }
    AddBootVirtual(linker, locale, "getUnicodeLocaleType", "(Ljava/lang/String;)Ljava/lang/String;", art::kAccPublic,
        [extensions_of](Runtime& rt, Object* object, Values args) {
            rt.NonNull(args[0].ref());
            if (!CallBootStatic(rt, kLocaleExtensions, "isValidUnicodeLocaleKey", "(Ljava/lang/String;)Z", args).i())
                rt.Fail("Ljava/lang/IllegalArgumentException;", "Invalid Unicode locale key");
            auto* extensions = extensions_of(object);
            return extensions ? interp::CallVirtual(rt, extensions, "getUnicodeLocaleType", "(Ljava/lang/String;)Ljava/lang/String;", args)
                              : Value{};
        });
    AddBootVirtual(linker, locale, "getExtension", "(C)Ljava/lang/String;", art::kAccPublic,
        [extensions_of](Runtime& rt, Object* object, Values args) {
            if (!CallBootStatic(rt, kLocaleExtensions, "isValidKey", "(C)Z", args).i())
                rt.Fail("Ljava/lang/IllegalArgumentException;", "Invalid locale extension key");
            auto* extensions = extensions_of(object);
            if (!extensions) return Value{};
            const auto key = CallBootStatic(rt, "Ljava/lang/Character;", "valueOf", "(C)Ljava/lang/Character;", args);
            return interp::CallVirtual(rt, extensions, "getExtensionValue", "(Ljava/lang/Character;)Ljava/lang/String;", std::array{key});
        });
    AddBootVirtual(linker, locale, "stripExtensions", "()Ljava/util/Locale;", art::kAccPublic,
        [extensions_of, slots](Runtime& rt, Object* object, Values) {
            if (!extensions_of(object)) return Value::Ref(object);
            interp::RootScope roots(rt);
            const auto base = roots.Hold(CallBootStatic(rt, kLocaleBase, "getInstance",
                "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Lsun/util/locale/BaseLocale;",
                std::array{object->fields[slots[0]], object->fields[slots[1]], object->fields[slots[2]], object->fields[slots[3]]}));
            return CallBootStatic(rt, kLocale, "getInstance",
                "(Lsun/util/locale/BaseLocale;Lsun/util/locale/LocaleExtensions;)Ljava/util/Locale;", std::array{base, Value{}});
        });
}

void RegisterSdkBootApis(interp::Vm& vm) {
    auto& linker = interp::JniBridge::From(vm.JniEnv()).Vm().linker;
    RegisterParcelFileDescriptor(vm, linker);
    RegisterClassLoaderResources(vm, linker);
    RegisterLocaleBuilder(vm, linker);
}

} // namespace
