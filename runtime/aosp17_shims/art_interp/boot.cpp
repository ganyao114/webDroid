#include "boot.h"
#include "unicode_data.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <optional>
#include <regex>
#include <thread>
#include <unordered_set>

#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif

#include "base/leb128.h"
#include "base/sdk_version.h"
#include "dex/code_item_accessors-inl.h"
#include "dex/dex_file-inl.h"
#include "dex/utf.h"

namespace wa::interp {

Value CallVirtual(Runtime& vm, Object* obj, std::string_view name, std::string_view sig, Values args) {
  Class& type = *vm.NonNull(obj).type;
  Method& method = vm.linker.FindMethod(type, name, sig, false);
  return vm.Invoke(vm.linker.VirtualMethod(type, method), obj, args);
}

bool JavaEquals(Runtime& vm, Object* left, Object* right) {
  if (left == right) return true;
  if (!left) return false;
  if (right && left->type == vm.string_class) return right->type == left->type && left->text == right->text;
  const std::array args{Value::Ref(right)};
  return CallVirtual(vm, left, "equals", "(Ljava/lang/Object;)Z", args).i();
}

std::u16string JavaText(Runtime& vm, Object* obj) {
  if (!obj) return u"null";
  if (obj->type->descriptor == kString) return obj->text;
  Object* result = CallVirtual(vm, obj, "toString", "()Ljava/lang/String;").ref();
  return result ? result->text : u"null";
}

Value StringValue(Runtime& vm, std::u16string text) { return Value::Ref(vm.NewString(std::move(text))); }
Value StringValue(Runtime& vm, std::string_view text) { return StringValue(vm, DecodeUtf8(text)); }
int32_t IdentityHash(Object* object) {
  return static_cast<int32_t>(std::hash<Object*>{}(object));
}

std::optional<Encoding> FindEncoding(std::u16string_view name) {
  std::u16string folded;
  for (char16_t ch : name) {
    if (ch >= u'A' && ch <= u'Z') ch += u'a' - u'A';
    if (ch != u'-' && ch != u'_') folded += ch;
  }
  if (folded == u"utf8") return Encoding::Utf8;
  if (folded == u"ascii" || folded == u"usascii") return Encoding::Ascii;
  if (folded == u"iso88591" || folded == u"latin1" || folded == u"88591") return Encoding::Latin1;
  if (folded == u"utf16" || folded == u"unicode") return Encoding::Utf16;
  if (folded == u"utf16le") return Encoding::Utf16Le;
  if (folded == u"utf16be") return Encoding::Utf16Be;
  if (folded == u"utf32") return Encoding::Utf32;
  if (folded == u"utf32le") return Encoding::Utf32Le;
  if (folded == u"utf32be") return Encoding::Utf32Be;
  return std::nullopt;
}

namespace {

Value Void(Runtime&, Object*, Values) { return {}; }

template<bool escape>
size_t ScanJsonString(std::u16string_view text, size_t start, char16_t quote) {
#ifdef __wasm_simd128__
  const auto quotes = wasm_i16x8_splat(quote);
  const auto backslashes = wasm_i16x8_splat(u'\\');
  for (; text.size() - start >= 8; start += 8) {
    const auto chars = wasm_v128_load(text.data() + start);
    auto matches = wasm_v128_or(wasm_i16x8_eq(chars, quotes), wasm_i16x8_eq(chars, backslashes));
    if constexpr (escape) {
      matches = wasm_v128_or(matches, wasm_u16x8_le(chars, wasm_i16x8_splat(0x1f)));
      matches = wasm_v128_or(matches, wasm_i16x8_eq(chars, wasm_i16x8_splat(u'/')));
    }
    if (const auto mask = wasm_i16x8_bitmask(matches)) return start + std::countr_zero(mask);
  }
#endif
  for (; start < text.size(); ++start) {
    const auto ch = text[start];
    if (ch == quote || ch == u'\\' || (escape && (ch <= 0x1f || ch == u'/'))) break;
  }
  return start;
}

template<class Number> std::string NumberText(Number value) {
  char buffer[96];
  if constexpr (std::is_floating_point_v<Number>) {
    if (std::isnan(value)) return "NaN";
    if (std::isinf(value)) return value < 0 ? "-Infinity" : "Infinity";
    const auto format = value == 0 || (std::abs(value) >= 0.001 && std::abs(value) < 1e7)
        ? std::chars_format::fixed : std::chars_format::scientific;
    auto [end, ec] = std::to_chars(buffer, buffer + sizeof(buffer), value, format);
    std::string text(buffer, end);
    auto exponent = text.find('e');
    if (text.find('.') == std::string::npos) text.insert(exponent == text.npos ? text.size() : exponent, ".0");
    exponent = text.find('e');
    if (exponent != text.npos) {
      text[exponent] = 'E';
      size_t first = exponent + 1;
      if (text[first] == '+') text.erase(first, 1);
      if (text[first] == '-') ++first;
      while (first + 1 < text.size() && text[first] == '0') text.erase(first, 1);
    }
    return text;
  } else {
    auto [end, ec] = std::to_chars(buffer, buffer + sizeof(buffer), value);
    return std::string(buffer, end);
  }
}

std::string Hex(uint64_t value) {
  char buffer[16];
  auto [end, ec] = std::to_chars(buffer, buffer + sizeof(buffer), value, 16);
  return std::string(buffer, end);
}

std::string ClassName(const Class& cls) {
  if (cls.IsPrimitive()) {
    switch (cls.descriptor.front()) {
      case 'Z': return "boolean";
      case 'B': return "byte";
      case 'S': return "short";
      case 'C': return "char";
      case 'I': return "int";
      case 'J': return "long";
      case 'F': return "float";
      case 'D': return "double";
      case 'V': return "void";
      default: std::unreachable();
    }
  }
  std::string name = cls.descriptor;
  if (!cls.IsArray()) name = name.substr(1, name.size() - 2);
  std::ranges::replace(name, '/', '.');
  return name;
}

std::string SimpleClassName(const Class& cls) {
  if (cls.IsArray()) return SimpleClassName(*cls.component) + "[]";
  if (cls.IsPrimitive()) return ClassName(cls);
  if (cls.dex) {
    const auto& dex = *cls.dex;
    if (const auto* dir = dex.GetAnnotationsDirectory(dex.GetClassDef(cls.definition))) {
      if (const auto* set = dex.GetClassAnnotationSet(dir)) {
        for (uint32_t i = 0; i < set->size_; ++i) {
          const uint8_t* annotation = dex.GetAnnotationItem(set, i)->annotation_;
          const auto type = art::dex::TypeIndex(art::DecodeUnsignedLeb128(&annotation));
          if (dex.GetTypeDescriptorView(type) != "Ldalvik/annotation/InnerClass;") continue;
          const uint32_t count = art::DecodeUnsignedLeb128(&annotation);
          for (uint32_t j = 0; j < count; ++j) {
            const auto name = art::dex::StringIndex(art::DecodeUnsignedLeb128(&annotation));
            const uint8_t header = *annotation++;
            const auto kind = header & art::DexFile::kDexAnnotationValueTypeMask;
            const int width = header >> art::DexFile::kDexAnnotationValueArgShift;
            if (dex.GetStringView(name) == "name") {
              if (kind == art::DexFile::kDexAnnotationNull) return {};
              if (kind == art::DexFile::kDexAnnotationString) {
                const auto value = art::DexFile::ReadUnsignedInt(annotation, width, false);
                return std::string(dex.GetStringView(art::dex::StringIndex(value)));
              }
            }
            // InnerClass elements hold a name (String or null) and access flags (int).
            if (kind != art::DexFile::kDexAnnotationInt && kind != art::DexFile::kDexAnnotationString) break;
            annotation += width + 1;
          }
        }
      }
    }
  }
  const std::string_view descriptor = cls.descriptor;
  const size_t first = descriptor.find_last_of('/') + 1;
  return std::string(descriptor.substr(std::max<size_t>(1, first),
                                       descriptor.size() - std::max<size_t>(1, first) - 1));
}

const art::dex::AnnotationSetItem* ClassAnnotations(const Class& cls) {
  if (!cls.dex) return nullptr;
  const auto& dex = *cls.dex;
  const auto* dir = dex.GetAnnotationsDirectory(dex.GetClassDef(cls.definition));
  return dir ? dex.GetClassAnnotationSet(dir) : nullptr;
}

const uint8_t* ClassAnnotation(const Class& cls, std::string_view descriptor,
                              art::DexFile::DexVisibility visibility) {
  const auto* set = ClassAnnotations(cls);
  if (!set) return nullptr;
  const auto& dex = *cls.dex;
  for (uint32_t i = 0; i < set->size_; ++i) {
    const auto* item = dex.GetAnnotationItem(set, i);
    if (item->visibility_ != static_cast<uint8_t>(visibility)) continue;
    const uint8_t* data = item->annotation_;
    const auto type = art::dex::TypeIndex(art::DecodeUnsignedLeb128(&data));
    if (dex.GetTypeDescriptorView(type) == descriptor) return data;
  }
  return nullptr;
}

const uint8_t* ClassSystemAnnotation(const Class& cls, std::string_view descriptor) {
  return ClassAnnotation(cls, descriptor, art::DexFile::DexVisibility::kSystem);
}

std::optional<uint32_t> ClassAnnotationIndex(const Class& cls, std::string_view descriptor,
                                             uint8_t kind) {
  auto* value = ClassSystemAnnotation(cls, descriptor);
  if (!value || art::DecodeUnsignedLeb128(&value) != 1) return std::nullopt;
  const auto name = art::dex::StringIndex(art::DecodeUnsignedLeb128(&value));
  const auto header = *value++;
  const auto width = header >> art::DexFile::kDexAnnotationValueArgShift;
  if (cls.dex->GetStringView(name) != "value" || width > 3 ||
      (header & art::DexFile::kDexAnnotationValueTypeMask) != kind) return std::nullopt;
  return art::DexFile::ReadUnsignedInt(value, width, false);
}

Class* DeclaringClass(Runtime& vm, const Class& cls) {
  const auto type = ClassAnnotationIndex(cls, "Ldalvik/annotation/EnclosingClass;", art::DexFile::kDexAnnotationType);
  return type && *type < cls.dex->NumTypeIds() ?
      &vm.linker.Resolve(cls.dex->GetTypeDescriptorView(art::dex::TypeIndex(*type))) : nullptr;
}

const art::dex::MethodId* EnclosingDexMethod(const Class& cls) {
  const auto method = ClassAnnotationIndex(cls, "Ldalvik/annotation/EnclosingMethod;", art::DexFile::kDexAnnotationMethod);
  return method && *method < cls.dex->NumMethodIds() ? &cls.dex->GetMethodId(*method) : nullptr;
}

Value EnclosingMember(Runtime& vm, const Class& cls, bool constructor) {
  const auto* id = EnclosingDexMethod(cls);
  if (!id) return {};
  const auto name = cls.dex->GetMethodNameView(*id);
  if (name == "<clinit>" || (name == "<init>") != constructor) return {};
  auto& owner = vm.linker.Resolve(cls.dex->GetMethodDeclaringClassDescriptorView(*id));
  const auto member = owner.methods.find(MemberKey(name, cls.dex->GetMethodSignature(*id).ToString()));
  return member == owner.methods.end() ? Value{} : Value::Ref(vm.NewReflectedMethod(member->second));
}

uint32_t ClassModifiers(const Class& cls) {
  if (cls.IsArray()) {
    auto component = ClassModifiers(*cls.component);
    if (component & art::kAccInterface) component &= ~(art::kAccInterface | art::kAccStatic);
    return component | art::kAccAbstract | art::kAccFinal;
  }
  if (cls.IsPrimitive()) return art::kAccPublic | art::kAccAbstract | art::kAccFinal;
  const uint8_t* data = ClassSystemAnnotation(cls, "Ldalvik/annotation/InnerClass;");
  if (data) {
    const auto count = art::DecodeUnsignedLeb128(&data);
    for (uint32_t i = 0; i < count; ++i) {
      const auto name = art::dex::StringIndex(art::DecodeUnsignedLeb128(&data));
      const uint8_t header = *data++;
      const auto kind = header & art::DexFile::kDexAnnotationValueTypeMask;
      const auto width = header >> art::DexFile::kDexAnnotationValueArgShift;
      if (kind == art::DexFile::kDexAnnotationInt && cls.dex->GetStringView(name) == "accessFlags") {
        return art::DexFile::ReadUnsignedInt(data, width, false) & art::kAccJavaFlagsMask;
      }
      if (kind == art::DexFile::kDexAnnotationNull) continue;
      if (kind != art::DexFile::kDexAnnotationInt && kind != art::DexFile::kDexAnnotationString) break;
      data += width + 1;
    }
  }
  return cls.flags & art::kAccJavaFlagsMask;
}

std::optional<std::string> CanonicalClassName(Runtime& vm, const Class& cls, unsigned depth = 0) {
  if (depth == 256) return std::nullopt;
  if (cls.IsArray()) {
    if (auto name = CanonicalClassName(vm, *cls.component, depth + 1)) return *name + "[]";
    return std::nullopt;
  }
  if (ClassSystemAnnotation(cls, "Ldalvik/annotation/EnclosingMethod;")) return std::nullopt;
  const auto* owner = DeclaringClass(vm, cls);
  if (!owner) return ClassName(cls);
  const auto simple = SimpleClassName(cls);
  if (!simple.empty()) {
    if (auto name = CanonicalClassName(vm, *owner, depth + 1)) return *name + '.' + simple;
  }
  return std::nullopt;
}

const uint8_t* RuntimeAnnotationData(const Class& owner, const art::dex::AnnotationSetItem* set,
                                     std::string_view descriptor) {
  if (!set) return nullptr;
  const auto& dex = *owner.dex;
  for (uint32_t i = 0; i < set->size_; ++i) {
    const auto* item = dex.GetAnnotationItem(set, i);
    if (item->visibility_ != static_cast<uint8_t>(art::DexFile::DexVisibility::kRuntime)) continue;
    const uint8_t* data = item->annotation_;
    if (dex.GetTypeDescriptorView(art::dex::TypeIndex(art::DecodeUnsignedLeb128(&data))) ==
        descriptor) return data;
  }
  return nullptr;
}

bool HasClassAnnotation(const Class& type, std::string_view descriptor) {
  return ClassAnnotation(type, descriptor, art::DexFile::DexVisibility::kRuntime) != nullptr;
}

const art::dex::AnnotationSetItem* MethodAnnotations(const Method& method) {
  if (!method.owner->dex) return nullptr;
  const auto& dex = *method.owner->dex;
  const auto* directory = dex.GetAnnotationsDirectory(dex.GetClassDef(method.owner->definition));
  if (!directory) return nullptr;
  const auto* annotations = dex.GetMethodAnnotations(directory);
  for (uint32_t i = 0; i < directory->methods_size_; ++i) {
    if (annotations[i].method_idx_ == method.index) {
      return dex.GetMethodAnnotationSetItem(annotations[i]);
    }
  }
  return nullptr;
}

bool HasMethodAnnotation(const Method& method, std::string_view descriptor) {
  return RuntimeAnnotationData(*method.owner, MethodAnnotations(method), descriptor) != nullptr;
}

const uint8_t* MemberSystemAnnotation(const Class& owner, const art::dex::AnnotationSetItem* set,
                                      std::string_view descriptor) {
  if (!set) return nullptr;
  const auto& dex = *owner.dex;
  for (uint32_t i = 0; i < set->size_; ++i) {
    const auto* item = dex.GetAnnotationItem(set, i);
    if (item->visibility_ != static_cast<uint8_t>(art::DexFile::DexVisibility::kSystem)) continue;
    const uint8_t* data = item->annotation_;
    const auto type = art::dex::TypeIndex(art::DecodeUnsignedLeb128(&data));
    if (dex.GetTypeDescriptorView(type) == descriptor) return data;
  }
  return nullptr;
}

const uint8_t* MethodSystemAnnotation(const Method& method, std::string_view descriptor) {
  return MemberSystemAnnotation(*method.owner, MethodAnnotations(method), descriptor);
}

const art::dex::AnnotationSetRefList* ParameterAnnotations(const Method& method) {
  if (!method.owner->dex) return nullptr;
  const auto& dex = *method.owner->dex;
  const auto* directory = dex.GetAnnotationsDirectory(dex.GetClassDef(method.owner->definition));
  if (!directory) return nullptr;
  const auto* annotations = dex.GetParameterAnnotations(directory);
  for (uint32_t i = 0; i < directory->parameters_size_; ++i) {
    if (annotations[i].method_idx_ == method.index) return dex.GetParameterAnnotationSetRefList(&annotations[i]);
  }
  return nullptr;
}

Value ClassForName(Runtime& vm, Object* object, bool initialize) {
  const std::string name = EncodeUtf8(vm.NonNull(object).text);
  std::string descriptor = name.starts_with('[') ? name : "L" + name + ";";
  std::ranges::replace(descriptor, '.', '/');
  if (name.find('/') != name.npos || !vm.linker.HasClass(descriptor)) {
    return vm.SetDexException("Ljava/lang/ClassNotFoundException;", name);
  }
  Class& cls = vm.linker.Resolve(descriptor);
  if (initialize) vm.linker.Initialize(cls);
  return Value::Ref(vm.ClassObject(cls));
}

bool IsPublic(const Method& method) {
  return (method.flags & art::kAccPublic) ||
         (!method.owner->dex && !(method.flags & (art::kAccPrivate | art::kAccProtected)));
}

void CheckReflectiveAccess(Runtime& vm, const Class& owner, uint32_t flags, bool is_public,
                           std::string_view member) {
  if (is_public && (!owner.dex || (owner.flags & art::kAccPublic))) return;
  for (const RootScope* scope = vm.roots; scope; scope = scope->previous) {
    if (!scope->declaring_class) continue;
    const Class& caller = *scope->declaring_class;
    if (&caller == &owner) return;
    const auto package = [](const Class& cls) {
      return std::string_view(cls.descriptor).substr(0, cls.descriptor.find_last_of('/') + 1);
    };
    if (!(flags & art::kAccPrivate) && package(caller) == package(owner)) return;
    break;
  }
  vm.Fail("Ljava/lang/IllegalAccessException;", member);
}

void CheckReflectiveAccess(Runtime& vm, const Method& method) {
  if (IsPublic(method) && (!method.owner->dex || (method.owner->flags & art::kAccPublic))) return;
  CheckReflectiveAccess(vm, *method.owner, method.flags, IsPublic(method), method.QualifiedName());
}

constexpr std::string_view kBoxedPrimitives = "ZBCSIJFD";
constexpr std::array kBoxedTypes{"Ljava/lang/Boolean;", "Ljava/lang/Byte;", "Ljava/lang/Character;",
    "Ljava/lang/Short;", "Ljava/lang/Integer;", "Ljava/lang/Long;", "Ljava/lang/Float;", "Ljava/lang/Double;"};

Value BoxReflectivePrimitive(Runtime& vm, Value value, char type) {
  auto& cls = vm.linker.Resolve(kBoxedTypes[kBoxedPrimitives.find(type)]);
  auto& value_of = vm.linker.FindMethod(cls, "valueOf", std::string("(") + type + ")" + cls.descriptor, true);
  return vm.Invoke(value_of, nullptr, std::array{value});
}

Class& ReturnType(Runtime& vm, const Method& method) {
  const std::string_view signature = method.signature;
  return vm.linker.Resolve(signature.substr(signature.find(')') + 1));
}

constexpr auto kAnnotationFormatError = "Ljava/lang/annotation/AnnotationFormatError;";
constexpr auto kAnnotationFactory = "Llibcore/reflect/AnnotationFactory;";

void SkipAnnotationValue(Runtime& vm, const uint8_t*& data, unsigned depth = 0) {
  if (depth == 64) vm.Fail(kAnnotationFormatError, "Annotation nesting exceeds the limit");
  const uint8_t header = *data++;
  const auto kind = header & art::DexFile::kDexAnnotationValueTypeMask;
  const bool annotation = kind == art::DexFile::kDexAnnotationAnnotation;
  if (annotation || kind == art::DexFile::kDexAnnotationArray) {
    if (annotation) art::DecodeUnsignedLeb128(&data); // Type index.
    for (auto count = art::DecodeUnsignedLeb128(&data); count != 0; --count) {
      if (annotation) art::DecodeUnsignedLeb128(&data); // Element name.
      SkipAnnotationValue(vm, data, depth + 1);
    }
  } else if (kind != art::DexFile::kDexAnnotationNull && kind != art::DexFile::kDexAnnotationBoolean) {
    data += (header >> art::DexFile::kDexAnnotationValueArgShift) + 1;
  }
}

const uint8_t* FindAnnotationValue(Runtime& vm, const art::DexFile& dex, const uint8_t* data,
                                   std::string_view name) {
  for (auto count = art::DecodeUnsignedLeb128(&data); count != 0; --count) {
    const auto element = art::dex::StringIndex(art::DecodeUnsignedLeb128(&data));
    if (dex.GetStringView(element) == name) return data;
    SkipAnnotationValue(vm, data);
  }
  return nullptr;
}

Value MaterializeAnnotation(Runtime&, const art::DexFile&, const uint8_t*&, Class&, unsigned);

Value ReadAnnotationValue(Runtime& vm, const art::DexFile& dex, const uint8_t*& data,
                          Class& expected, unsigned depth) {
  if (depth == 64) vm.Fail(kAnnotationFormatError, "Annotation nesting exceeds the limit");
  const uint8_t header = *data++;
  const auto width = header >> art::DexFile::kDexAnnotationValueArgShift;
  const auto* scalar = data;
  using D = art::DexFile;
  const auto kind = header & D::kDexAnnotationValueTypeMask;
  if (kind == D::kDexAnnotationArray && expected.IsArray()) {
    const auto count = art::DecodeUnsignedLeb128(&data);
    RootScope roots(vm);
    auto* array = roots.Hold(vm.NewArray(expected, count));
    for (size_t i = 0; i < count; ++i) {
      array->SetArrayElement(i, ReadAnnotationValue(vm, dex, data, *expected.component, depth + 1));
    }
    return Value::Ref(array);
  }
  if (kind == D::kDexAnnotationAnnotation) {
    const auto index = art::dex::TypeIndex(art::DecodeUnsignedLeb128(&data));
    auto& type = vm.linker.Resolve(dex.GetTypeDescriptorView(index));
    if (&type == &expected) return MaterializeAnnotation(vm, dex, data, type, depth + 1);
    vm.Fail(kAnnotationFormatError, expected.descriptor);
  }
  if (kind == D::kDexAnnotationBoolean && expected.kind == 'Z') return Value::Int(width);
  data += width + 1;
  switch (kind) {
    case D::kDexAnnotationByte:   if (expected.kind == 'B') return Value::Int(D::ReadSignedInt(scalar, width)); break;
    case D::kDexAnnotationShort:  if (expected.kind == 'S') return Value::Int(D::ReadSignedInt(scalar, width)); break;
    case D::kDexAnnotationChar:
      if (expected.kind == 'C') return Value::Int(D::ReadUnsignedInt(scalar, width, false));
      break;
    case D::kDexAnnotationInt:    if (expected.kind == 'I') return Value::Int(D::ReadSignedInt(scalar, width)); break;
    case D::kDexAnnotationLong:   if (expected.kind == 'J') return Value::Long(D::ReadSignedLong(scalar, width)); break;
    case D::kDexAnnotationFloat:
      if (expected.kind == 'F') return Value::Float(std::bit_cast<float>(D::ReadUnsignedInt(scalar, width, true)));
      break;
    case D::kDexAnnotationDouble:
      if (expected.kind == 'D') return Value::Double(std::bit_cast<double>(D::ReadUnsignedLong(scalar, width, true)));
      break;
    case D::kDexAnnotationString:
      if (expected.descriptor == kString) {
        return StringValue(vm, dex.GetStringView(art::dex::StringIndex(D::ReadUnsignedInt(scalar, width, false))));
      }
      break;
    case D::kDexAnnotationType: {
      const auto type = art::dex::TypeIndex(D::ReadUnsignedInt(scalar, width, false));
      if (expected.descriptor == "Ljava/lang/Class;") {
        return Value::Ref(vm.ClassObject(vm.linker.Resolve(dex.GetTypeDescriptorView(type))));
      }
      break;
    }
    case D::kDexAnnotationEnum: {
      const auto index = D::ReadUnsignedInt(scalar, width, false);
      if (dex.GetFieldDeclaringClassDescriptorView(index) == expected.descriptor &&
          dex.GetFieldTypeDescriptorView(index) == expected.descriptor) {
        vm.linker.Initialize(expected);
        return vm.linker.FindField(expected, dex.GetFieldNameView(index), expected.descriptor, true).value;
      }
      break;
    }
  }
  vm.Fail(kAnnotationFormatError, expected.descriptor);
}

Value MaterializeAnnotation(Runtime& vm, const art::DexFile& dex, const uint8_t*& data,
                            Class& type, unsigned depth) {
  // Use Android's libcore annotation proxy and element validation, as ART does.
  auto& array_class = vm.linker.Resolve("[Llibcore/reflect/AnnotationMember;");
  auto& member_class = *array_class.component;
  auto& constructor = vm.linker.FindMethod(member_class, "<init>",
      "(Ljava/lang/String;Ljava/lang/Object;Ljava/lang/Class;Ljava/lang/reflect/Method;)V", false);
  const auto count = art::DecodeUnsignedLeb128(&data);
  RootScope roots(vm);
  auto* members = roots.Hold(vm.NewArray(array_class, count));
  for (size_t i = 0; i < count; ++i) {
    const auto name = dex.GetStringView(art::dex::StringIndex(art::DecodeUnsignedLeb128(&data)));
    const auto method = std::ranges::find_if(type.methods, [&](const auto& entry) {
      return entry.second.name == name && entry.second.IsVirtual() && entry.second.shorty.size() == 1;
    });
    if (method == type.methods.end()) vm.Fail(kAnnotationFormatError, name);
    auto& value_type = ReturnType(vm, method->second);
    RootScope temporary(vm);
    auto value = ReadAnnotationValue(vm, dex, data, value_type, depth);
    if (value_type.IsPrimitive()) value = BoxReflectivePrimitive(vm, value, value_type.kind);
    temporary.Hold(value);
    auto* reflected = temporary.Hold(vm.NewReflectedMethod(method->second));
    members->SetReferenceElement(i, vm.NewObject(member_class, constructor,
        std::array{temporary.Hold(StringValue(vm, name)), value,
                   Value::Ref(vm.ClassObject(value_type)), Value::Ref(reflected)}));
  }
  auto& factory = vm.linker.Resolve(kAnnotationFactory);
  vm.linker.Initialize(factory);
  auto& create = vm.linker.FindMethod(factory, "createAnnotation",
      "(Ljava/lang/Class;[Llibcore/reflect/AnnotationMember;)Ljava/lang/annotation/Annotation;", true);
  return vm.Invoke(create, nullptr, std::array{Value::Ref(vm.ClassObject(type)), Value::Ref(members)});
}

Value RuntimeAnnotations(Runtime& vm, const Class& owner, const art::dex::AnnotationSetItem* set,
                         bool inherit = false) {
  struct Annotation {
    const art::DexFile* dex;
    const uint8_t* data;
    Class* type;
  };
  std::vector<Annotation> visible;
  const auto collect = [&](const art::DexFile& dex, const art::dex::AnnotationSetItem& annotations, bool inherited) {
    for (uint32_t i = 0; i < annotations.size_; ++i) {
      const auto* item = dex.GetAnnotationItem(&annotations, i);
      if (item->visibility_ != static_cast<uint8_t>(art::DexFile::DexVisibility::kRuntime)) continue;
      const uint8_t* data = item->annotation_;
      auto& type = vm.linker.Resolve(dex.GetTypeDescriptorView(art::dex::TypeIndex(art::DecodeUnsignedLeb128(&data))));
      if (inherited && (!HasClassAnnotation(type, "Ljava/lang/annotation/Inherited;") ||
          std::ranges::any_of(visible, [&](const auto& entry) { return entry.type == &type; }))) continue;
      visible.push_back({&dex, data, &type});
    }
  };
  if (set) collect(*owner.dex, *set, false);
  if (inherit && !owner.IsInterface()) {
    for (const auto* parent = owner.super; parent; parent = parent->super) {
      if (const auto* annotations = ClassAnnotations(*parent)) collect(*parent->dex, *annotations, true);
    }
  }
  auto& array = vm.linker.Resolve("[Ljava/lang/annotation/Annotation;");
  RootScope roots(vm);
  auto* result = roots.Hold(vm.NewArray(array, visible.size()));
  for (size_t i = 0; i < visible.size(); ++i) {
    auto [dex, data, type] = visible[i];
    result->SetReferenceElement(i, MaterializeAnnotation(vm, *dex, data, *type, 0).ref());
  }
  return Value::Ref(result);
}

Value ReadParameterAnnotations(Runtime& vm, Object* self, Values) {
  const auto& method = *self->reflected_method;
  const auto* parameters = ParameterAnnotations(method);
  RootScope roots(vm);
  auto& array = vm.linker.Resolve("[[Ljava/lang/annotation/Annotation;");
  auto* result = roots.Hold(vm.NewArray(array, method.shorty.size() - 1));
  for (size_t i = 0; i < result->ArrayLength(); ++i) {
    const auto* set = parameters && i < parameters->size_ ?
        method.owner->dex->DataPointer<art::dex::AnnotationSetItem>(parameters->list_[i].annotations_off_) : nullptr;
    result->SetReferenceElement(i, RuntimeAnnotations(vm, *method.owner, set).ref());
  }
  return Value::Ref(result);
}

Value ReadMethodExceptions(Runtime& vm, Object* self, Values) {
  const auto& method = *self->reflected_method;
  auto& array = vm.linker.Resolve("[Ljava/lang/Class;");
  const auto* data = MethodSystemAnnotation(method, "Ldalvik/annotation/Throws;");
  if (data) data = FindAnnotationValue(vm, *method.owner->dex, data, "value");
  return data ? ReadAnnotationValue(vm, *method.owner->dex, data, array, 0)
              : Value::Ref(vm.NewArray(array, 0));
}

Value ReflectionDefaultValue(Runtime& vm, const Method& method) {
  auto* data = ClassSystemAnnotation(*method.owner, "Ldalvik/annotation/AnnotationDefault;");
  if (!data) return {};
  const auto& dex = *method.owner->dex;
  data = FindAnnotationValue(vm, dex, data, "value");
  if (!data || *data++ != art::DexFile::kDexAnnotationAnnotation) return {};
  art::DecodeUnsignedLeb128(&data); // Type index of the annotation declaring the defaults.
  data = FindAnnotationValue(vm, dex, data, method.name);
  if (!data) return {};
  auto& type = ReturnType(vm, method);
  const auto value = ReadAnnotationValue(vm, dex, data, type, 0);
  return type.IsPrimitive() ? BoxReflectivePrimitive(vm, value, type.kind) : value;
}

Value WidenPrimitive(Runtime& vm, Value value, char from, char to) {
  if (from == to) return value;
  constexpr std::array<std::string_view, 8> widen{"", "SIJFD", "IJFD", "IJFD", "JFD", "FD", "D", ""};
  const auto type = kBoxedPrimitives.find(from);
  if (type == kBoxedPrimitives.npos || !widen[type].contains(to)) vm.Fail("Ljava/lang/IllegalArgumentException;");
  if (to == 'D') {
    if (from == 'F') return Value::Double(value.f());
    return Value::Double(from == 'J' ? value.j() : value.i());
  }
  if (to == 'F') return Value::Float(from == 'J' ? value.j() : value.i());
  if (to == 'J') return Value::Long(value.i());
  return Value::Int(value.i());
}

Value ReflectArgument(Runtime& vm, Value argument, Class& type) {
  Object* object = argument.ref();
  if (!type.IsPrimitive()) {
    if (object && !vm.linker.IsAssignable(type, *object->type)) vm.Fail("Ljava/lang/IllegalArgumentException;");
    return argument;
  }
  if (!object) vm.Fail("Ljava/lang/IllegalArgumentException;");
  const auto wrapper = std::ranges::find(kBoxedTypes, object->type->descriptor);
  if (wrapper == kBoxedTypes.end()) vm.Fail("Ljava/lang/IllegalArgumentException;");
  return WidenPrimitive(vm, object->payload.Get(), kBoxedPrimitives[wrapper - kBoxedTypes.begin()], type.kind);
}

std::vector<Value> ReflectArguments(Runtime& vm, const Method& method, Object* array) {
  const auto supplied = array ? std::as_const(*array).ReferenceArray() : std::span<Object* const>{};
  if (supplied.size() + 1 != method.shorty.size()) vm.Fail("Ljava/lang/IllegalArgumentException;");
  std::vector<Value> arguments;
  arguments.reserve(supplied.size());
  size_t first = 1;
  for (auto* value : supplied) {
    size_t end = first;
    while (method.signature[end] == '[') ++end;
    if (method.signature[end] == 'L') end = method.signature.find(';', end);
    Class& parameter = vm.linker.Resolve(std::string_view(method.signature).substr(first, end - first + 1));
    arguments.push_back(ReflectArgument(vm, Value::Ref(value), parameter));
    first = end + 1;
  }
  return arguments;
}

Value InvokeProxy(Runtime& vm, Object* proxy, Method& method, Values args) {
  RootScope roots(vm, args, proxy);
  auto* reflected = roots.Hold(vm.NewReflectedMethod(method));
  Object* boxed = nullptr;
  if (!args.empty()) {
    boxed = roots.Hold(vm.NewArray(vm.linker.Resolve("[Ljava/lang/Object;"), args.size()));
    for (size_t i = 0; i < args.size(); ++i) {
      const auto type = method.shorty[i + 1];
      boxed->SetReferenceElement(i, (type == 'L' ? args[i] : BoxReflectivePrimitive(vm, args[i], type)).ref());
    }
  }
  auto& base = vm.linker.Resolve("Ljava/lang/reflect/Proxy;");
  auto& dispatch = vm.linker.FindMethod(base, "invoke",
      "(Ljava/lang/reflect/Proxy;Ljava/lang/reflect/Method;[Ljava/lang/Object;)Ljava/lang/Object;", true);
  return vm.ProxyCall(method, [&] {
    return vm.Invoke(dispatch, nullptr,
        std::array{Value::Ref(proxy), Value::Ref(reflected), Value::Ref(boxed)});
  });
}

Value ProxyClass(Runtime& vm, Object*, Values args) {
  constexpr auto kProxy = "Ljava/lang/reflect/Proxy;";
  constexpr auto kHandlerConstructor = "(Ljava/lang/reflect/InvocationHandler;)V";
  const auto requested = vm.NonNull(args[1].ref()).ReferenceArray();
  if (requested.size() > 65535) vm.Fail("Ljava/lang/IllegalArgumentException;", "Too many proxy interfaces");
  std::vector<Class*> interfaces;
  std::vector<std::string> descriptors;
  std::set<Class*> members;
  std::string_view nonpublic_package;
  for (auto* value : requested) {
    auto* interface = vm.NonNull(value).represented_class;
    if (!interface->IsInterface() || !members.insert(interface).second) {
      vm.Fail("Ljava/lang/IllegalArgumentException;", interface->descriptor);
    }
    if (!(interface->flags & art::kAccPublic)) {
      const auto name = std::string_view(interface->descriptor);
      const auto slash = name.find_last_of('/');
      const auto package = name.substr(0, slash == name.npos ? 1 : slash + 1);
      if (!nonpublic_package.empty() && package != nonpublic_package) {
        vm.Fail("Ljava/lang/IllegalArgumentException;", "Non-public proxy interfaces use different packages");
      }
      nonpublic_package = package;
    }
    interfaces.push_back(interface);
    descriptors.push_back(interface->descriptor);
  }
  const auto prefix = nonpublic_package.empty() ? "Lorg/wasmandroid/reflect/" : nonpublic_package;
  std::string key;
  for (const auto& descriptor : descriptors) key += descriptor;
  const auto stem = std::string(prefix) + "$Proxy" + std::to_string(std::hash<std::string>{}(key));
  auto name = stem + ';';
  for (size_t suffix = 1; vm.linker.HasClass(name); ++suffix) {
    auto& existing = vm.linker.Resolve(name);
    if (!existing.dex && (existing.flags & art::kAccClassIsProxy) &&
        existing.interface_descriptors == descriptors) {
      return Value::Ref(vm.ClassObject(existing));
    }
    name = stem + "$" + std::to_string(suffix) + ';';
  }
  std::map<std::string, Method*> methods;
  auto& object = vm.linker.Resolve(kObject);
  for (const auto& [name, sig] : {std::pair{"equals", "(Ljava/lang/Object;)Z"}, {"hashCode", "()I"},
                                  {"toString", "()Ljava/lang/String;"}}) {
    methods.emplace(MemberKey(name, sig), &vm.linker.FindMethod(object, name, sig, false));
  }
  std::set<Class*> visited;
  const auto collect = [&](const auto& visit, Class& interface) -> void {
    if (!visited.insert(&interface).second) return;
    for (auto& [key, method] : interface.methods) {
      if (method.IsVirtual()) methods.emplace(key, &method);
    }
    for (auto* parent : interface.interfaces) visit(visit, *parent);
  };
  for (auto* interface : interfaces) collect(collect, *interface);
  auto& generated = vm.linker.Define(name, kProxy, art::kAccFinal | art::kAccClassIsProxy |
      (nonpublic_package.empty() ? art::kAccPublic : 0));
  generated.interface_descriptors = std::move(descriptors);
  vm.linker.AddMethod(generated, "<init>", kHandlerConstructor, art::kAccPublic,
      [base = &vm.linker.FindMethod(vm.linker.Resolve(kProxy), "<init>", kHandlerConstructor, false)](
          Runtime& runtime, Object* self, Values arguments) {
        return runtime.Invoke(*base, self, arguments);
      });
  for (const auto& [key, method] : methods) {
    vm.linker.AddMethod(generated, method->name, method->signature, art::kAccPublic | art::kAccFinal,
        [method](Runtime& runtime, Object* self, Values arguments) {
          return InvokeProxy(runtime, self, *method, arguments);
        });
  }
  vm.linker.Resolve(generated.descriptor);
  return Value::Ref(vm.ClassObject(generated));
}

std::string ReflectParameters(Runtime& vm, Object* array) {
  std::string signature = "(";
  if (array) {
    for (auto* parameter : array->ReferenceArray()) {
      signature += vm.NonNull(parameter).represented_class->descriptor;
    }
  }
  return signature + ")";
}

Method* FindReflectedMethod(Class& type, std::string_view name, std::string_view parameters,
                            bool declared, bool include_static = true) {
  Method* bridge = nullptr;
  for (auto& [key, method] : type.methods) {
    if (method.name != name || !method.signature.starts_with(parameters) ||
        (!declared && !IsPublic(method)) || (!include_static && method.IsStatic())) continue;
    if (!(method.flags & art::kAccBridge)) return &method;
    bridge = &method;
  }
  if (bridge || declared) return bridge;
  if (type.super) {
    if (auto* method = FindReflectedMethod(*type.super, name, parameters, false, include_static)) return method;
  }
  for (auto* iface : type.interfaces) {
    if (auto* method = FindReflectedMethod(*iface, name, parameters, false, false)) return method;
  }
  return nullptr;
}

Value PublicMethods(Runtime& vm, Class& type) {
  std::map<std::string_view, Method*> methods;
  const auto add = [&](Class& declaring, bool include_static) {
    for (auto& [key, method] : declaring.methods) {
      if (method.name.starts_with('<') || !IsPublic(method) || (!include_static && method.IsStatic()))
        continue;
      auto [entry, inserted] = methods.try_emplace(key, &method);
      if (!inserted && declaring.IsInterface() && entry->second->owner->IsInterface() &&
          vm.linker.IsAssignable(*entry->second->owner, declaring)) {
        entry->second = &method;
      }
    }
  };
  const auto parent = [](Class& type) { return type.IsInterface() ? nullptr : type.super; };
  for (auto* current = &type; current; current = parent(*current)) add(*current, true);
  std::unordered_set<const Class*> visited;
  const auto add_interfaces = [&](auto&& visit, Class& declaring) -> void {
    for (auto* iface : declaring.interfaces) {
      if (!visited.insert(iface).second) continue;
      add(*iface, false);
      visit(visit, *iface);
    }
  };
  for (auto* current = &type; current; current = parent(*current)) add_interfaces(add_interfaces, *current);

  RootScope roots(vm);
  auto* result = roots.Hold(vm.NewArray(vm.linker.Resolve("[Ljava/lang/reflect/Method;"), methods.size()));
  size_t index = 0;
  for (const auto& [key, method] : methods) result->SetReferenceElement(index++, vm.NewReflectedMethod(*method));
  return Value::Ref(result);
}

Value ReflectedParameterTypes(Runtime& vm, Object* self, Values) {
  const std::string_view signature = self->reflected_method->signature;
  auto parameters = signature.substr(1, signature.find(')') - 1);
  std::vector<Class*> types;
  while (!parameters.empty()) {
    const auto component = parameters.find_first_not_of('[');
    const auto length = parameters[component] == 'L' ? parameters.find(';', component) + 1 : component + 1;
    types.push_back(&vm.linker.Resolve(parameters.substr(0, length)));
    parameters.remove_prefix(length);
  }
  RootScope roots(vm);
  auto* result = roots.Hold(vm.NewArray(vm.linker.Resolve("[Ljava/lang/Class;"), types.size()));
  for (size_t i = 0; i < types.size(); ++i) result->SetReferenceElement(i, vm.ClassObject(*types[i]));
  return Value::Ref(result);
}

Value EnumConstants(Runtime& vm, Class& type) {
  if (!(type.flags & art::kAccEnum) || !type.super || type.super->descriptor != "Ljava/lang/Enum;") return {};
  return vm.Invoke(vm.linker.FindMethod(type, "values", "()[" + type.descriptor, true), nullptr, {});
}

const art::dex::AnnotationSetItem* FieldAnnotations(const Field& field) {
  if (!field.owner->dex) return nullptr;
  const auto& dex = *field.owner->dex;
  const auto* directory = dex.GetAnnotationsDirectory(dex.GetClassDef(field.owner->definition));
  if (!directory) return nullptr;
  const auto* annotations = dex.GetFieldAnnotations(directory);
  for (uint32_t i = 0; i < directory->fields_size_; ++i) {
    const auto& id = dex.GetFieldId(annotations[i].field_idx_);
    if (dex.GetFieldNameView(id) == field.name && dex.GetFieldTypeDescriptorView(id) == field.type) {
      return dex.GetFieldAnnotationSetItem(annotations[i]);
    }
  }
  return nullptr;
}

bool IsReflectivelyUnmodifiable(const Runtime& vm, const Field& field) {
  if (!(field.flags & art::kAccFinal)) return false;
  if (field.flags & art::kAccMonotonic) return true;
  // ART preserves reflective static-final writes for apps targeting Android B or older.
  return field.is_static && !art::IsSdkVersionSetAndAtMost(vm.target_sdk_version, art::SdkVersion::kB);
}

Value& ReflectiveFieldValue(Runtime& vm, Object& mirror, Object* receiver, bool write) {
  const auto& field = *mirror.reflected_field;
  if (!mirror.payload.Get().i()) {
    CheckReflectiveAccess(vm, *field.owner, field.flags, field.flags & art::kAccPublic, field.name);
  }
  if (write && (IsReflectivelyUnmodifiable(vm, field) ||
                ((field.flags & art::kAccFinal) && !mirror.payload.Get().i()))) {
    vm.Fail("Ljava/lang/IllegalAccessException;", field.name);
  }
  if (field.is_static) {
    vm.linker.Initialize(*field.owner);
    return mirror.reflected_field->value;
  }
  auto& object = vm.NonNull(receiver);
  if (!vm.linker.IsAssignable(*field.owner, *object.type)) vm.Fail("Ljava/lang/IllegalArgumentException;");
  return object.fields[field.slot];
}

Field* FindPublicField(const Class& owner, std::string_view name) {
  const auto field = std::ranges::find_if(owner.field_order, [name](const Field* field) {
    return field->name == name && (field->flags & art::kAccPublic);
  });
  if (field != owner.field_order.end()) return *field;
  for (const auto* iface : owner.interfaces) {
    if (auto* result = FindPublicField(*iface, name)) return result;
  }
  return owner.super ? FindPublicField(*owner.super, name) : nullptr;
}

Object* ReflectField(Runtime& vm, Field& field) {
  auto& type = vm.linker.Resolve("Ljava/lang/reflect/Field;");
  RootScope roots(vm);
  auto* mirror = roots.Hold(vm.heap.Allocate(vm, type));
  mirror->reflected_field = &field;
  const auto initialize = [&](std::string_view name, std::string_view signature, Value value) {
    mirror->SetField(vm.linker.FindField(type, name, signature, false).slot, value);
  };
  initialize("accessFlags", "I", Value::Int(field.flags));
  initialize("offset", "I", Value::Int(static_cast<int32_t>(field.slot)));
  initialize("declaringClass", "Ljava/lang/Class;", Value::Ref(vm.ClassObject(*field.owner)));
  initialize("type", "Ljava/lang/Class;", Value::Ref(vm.ClassObject(vm.linker.Resolve(field.type))));
  return mirror;
}

void InstallFieldReflection(ClassLinker& linker, Class& cls) {
  constexpr auto descriptor = "Ljava/lang/reflect/Field;";
  for (const bool declared : {false, true}) {
    linker.AddMethod(cls, declared ? "getDeclaredField" : "getField",
                     "(Ljava/lang/String;)Ljava/lang/reflect/Field;", 0,
      [declared](Runtime& vm, Object* self, Values a) {
        const auto& owner = *self->represented_class;
        const auto name = EncodeUtf8(vm.NonNull(a[0].ref()).text);
        Field* field = nullptr;
        if (declared) {
          const auto match = std::ranges::find(owner.field_order, name, &Field::name);
          if (match != owner.field_order.end()) field = *match;
        } else {
          field = FindPublicField(owner, name);
        }
        if (!field) return vm.SetDexException("Ljava/lang/NoSuchFieldException;", name);
        return Value::Ref(ReflectField(vm, *field));
      });
    linker.AddMethod(cls, declared ? "getDeclaredFields" : "getFields", "()[Ljava/lang/reflect/Field;", 0,
      [declared](Runtime& vm, Object* self, Values) {
        std::vector<Field*> fields;
        std::unordered_set<const Class*> visited;
        const auto gather = [&](auto&& visit, const Class& type) -> void {
          if (!visited.insert(&type).second) return;
          for (auto* field : type.field_order)
            if (declared || (field->flags & art::kAccPublic)) fields.push_back(field);
          if (declared) return;
          for (auto* iface : type.interfaces) visit(visit, *iface);
          if (type.super && !type.IsInterface()) visit(visit, *type.super);
        };
        gather(gather, *self->represented_class);
        RootScope roots(vm);
        auto* array = roots.Hold(vm.NewArray(vm.linker.Resolve("[Ljava/lang/reflect/Field;"), fields.size()));
        for (size_t i = 0; i < fields.size(); ++i) array->SetReferenceElement(i, ReflectField(vm, *fields[i]));
        return Value::Ref(array);
      });
  }
  const auto bind = [&](std::string_view name, std::string_view sig, Builtin fn) {
    linker.AddBootNative(descriptor, name, sig, std::move(fn));
  };
  bind("getNameInternal", "()Ljava/lang/String;", [](Runtime& vm, Object* self, Values) {
    return StringValue(vm, self->reflected_field->name);
  });
  bind("get", "(Ljava/lang/Object;)Ljava/lang/Object;", [](Runtime& vm, Object* self, Values a) {
    const auto value = ReflectiveFieldValue(vm, *self, a[0].ref(), false);
    const char type = self->reflected_field->value_type;
    return IsReference(type) ? value : BoxReflectivePrimitive(vm, value, type);
  });
  bind("set", "(Ljava/lang/Object;Ljava/lang/Object;)V", [](Runtime& vm, Object* self, Values a) {
    auto& storage = ReflectiveFieldValue(vm, *self, a[0].ref(), true);
    auto& type = vm.linker.Resolve(self->reflected_field->type);
    const auto value = ReflectArgument(vm, a[1], type);
    if (self->reflected_field->is_static) {
      vm.linker.StoreStatic(*self->reflected_field, value);
    } else {
      if (value.ref()) vm.heap.WriteBarrier(a[0].ref(), value.ref());
      storage = value;
    }
    return Value{};
  });
  constexpr std::array labels{"Boolean", "Byte", "Char", "Short", "Int", "Long", "Float", "Double"};
  for (auto i = 0u; i < labels.size(); ++i) {
    const auto type = kBoxedPrimitives[i];
    bind(std::string("get") + labels[i], std::string("(Ljava/lang/Object;)") + type,
        [type](Runtime& vm, Object* self, Values a) {
          const auto value = ReflectiveFieldValue(vm, *self, a[0].ref(), false);
          return WidenPrimitive(vm, value, self->reflected_field->value_type, type);
        });
    bind(std::string("set") + labels[i], std::string("(Ljava/lang/Object;") + type + ")V",
        [type](Runtime& vm, Object* self, Values a) {
          auto& storage = ReflectiveFieldValue(vm, *self, a[0].ref(), true);
          storage = WidenPrimitive(vm, a[1], type, self->reflected_field->value_type);
          return Value{};
        });
  }
  bind("isUnmodifiable0", "()Z", [](Runtime& vm, Object* self, Values) {
    return Value::Int(IsReflectivelyUnmodifiable(vm, *self->reflected_field));
  });
  bind("getSignatureAnnotation", "()[Ljava/lang/String;", [](Runtime& vm, Object* self, Values) {
    const auto& field = *self->reflected_field;
    const auto* data = MemberSystemAnnotation(*field.owner, FieldAnnotations(field), "Ldalvik/annotation/Signature;");
    if (data) data = FindAnnotationValue(vm, *field.owner->dex, data, "value");
    return data ? ReadAnnotationValue(vm, *field.owner->dex, data, vm.linker.Resolve("[Ljava/lang/String;"), 0)
                : Value{};
  });
  bind("isAnnotationPresentNative", "(Ljava/lang/Class;)Z",
      [](Runtime& vm, Object* self, Values a) {
        const auto& field = *self->reflected_field;
        const auto& annotation = *vm.NonNull(a[0].ref()).represented_class;
        return Value::Int(RuntimeAnnotationData(*field.owner, FieldAnnotations(field), annotation.descriptor) != nullptr);
      });
  bind("getAnnotationNative", "(Ljava/lang/Class;)Ljava/lang/annotation/Annotation;",
      [](Runtime& vm, Object* self, Values a) {
        const auto& field = *self->reflected_field;
        auto& annotation = *vm.NonNull(a[0].ref()).represented_class;
        auto* data = RuntimeAnnotationData(*field.owner, FieldAnnotations(field), annotation.descriptor);
        return data ? MaterializeAnnotation(vm, *field.owner->dex, data, annotation, 0) : Value{};
      });
  bind("getDeclaredAnnotations", "()[Ljava/lang/annotation/Annotation;", [](Runtime& vm, Object* self, Values) {
    const auto& field = *self->reflected_field;
    return RuntimeAnnotations(vm, *field.owner, FieldAnnotations(field));
  });
}

void InstallReflection(Runtime& vm, Class& cls) {
  auto& cl = vm.linker;
  // The upstream reflection interfaces are available with the framework DEX.
  static constexpr std::string_view class_interfaces[]{
      "Ljava/lang/reflect/AnnotatedElement;", "Ljava/lang/reflect/GenericDeclaration;", "Ljava/lang/reflect/Type;"};
  cls.optional_boot_interfaces = class_interfaces;
  auto& annotation_interface =
      cl.Define("Ljava/lang/annotation/Annotation;", kObject, art::kAccInterface | art::kAccAbstract);
  cl.AddMethod(annotation_interface, "annotationType", "()Ljava/lang/Class;",
      art::kAccPublic | art::kAccAbstract);
  auto& loader = cl.Define("Ljava/lang/ClassLoader;", kObject, art::kAccAbstract);
  auto& parent = cl.AddField(loader, "parent", loader.descriptor, false);
  cl.AddMethod(loader, "<init>", "()V", art::kAccProtected, Void);
  cl.AddMethod(loader, "<init>", "(Ljava/lang/ClassLoader;)V", art::kAccProtected,
      [&parent](Runtime&, Object* self, Values args) {
        self->SetField(parent.slot, args[0]);
        return Value{};
      });
  auto& class_loader = cl.AddField(cls, "appLoader", loader.descriptor, true);
  const Builtin system_loader = [&loader, &class_loader](Runtime& vm, Object*, Values) {
    if (class_loader.value.ref()) return class_loader.value;
    const auto dex_path = vm.system_properties.find("java.class.path");
    constexpr auto path_loader = "Ldalvik/system/PathClassLoader;";
    if (dex_path != vm.system_properties.end() && vm.linker.HasClass(path_loader)) {
      auto& type = vm.linker.Resolve(path_loader);
      auto& ctor = vm.linker.FindMethod(type, "<init>",
          "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/ClassLoader;)V", false);
      RootScope roots(vm);
      auto path = roots.Hold(StringValue(vm, dex_path->second));
      const auto lib_dir = vm.system_properties.find("org.wasmandroid.nativeLibraryDir");
      auto libraries = lib_dir == vm.system_properties.end() ? Value{} : roots.Hold(StringValue(vm, lib_dir->second));
      class_loader.value = Value::Ref(vm.NewObject(type, ctor, std::array{path, libraries, Value{}}));
    } else {
      class_loader.value = Value::Ref(vm.heap.Allocate(vm, vm.linker.Resolve(loader.descriptor)));
    }
    return class_loader.value;
  };
  cl.AddMethod(loader, "getSystemClassLoader", "()Ljava/lang/ClassLoader;", art::kAccStatic, system_loader);
  cl.AddMethod(loader, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;", 0,
      [](Runtime& vm, Object*, Values a) { return ClassForName(vm, a[0].ref(), false); });
  cl.AddMethod(loader, "getParent", "()Ljava/lang/ClassLoader;", 0,
      [&parent](Runtime&, Object* self, Values) { return self->fields[parent.slot]; });
  cl.AddMethod(loader, "getResourceAsStream", "(Ljava/lang/String;)Ljava/io/InputStream;", 0,
      [](Runtime& vm, Object*, Values args) {
        const auto name = EncodeUtf8(vm.NonNull(args[0].ref()).text, false);
        auto contents = vm.linker.ReadApkResource(name);
        if (!contents) return Value{};
        RootScope roots(vm);
        auto* bytes = roots.Hold(vm.NewArray(vm.linker.Resolve("[B"), contents->size()));
        vm.WritePrimitiveArray(*bytes, 0, *contents);
        auto& stream = vm.linker.Resolve("Ljava/io/ByteArrayInputStream;");
        auto& constructor = vm.linker.FindMethod(stream, "<init>", "([B)V", false);
        return Value::Ref(vm.NewObject(stream, constructor, std::array{Value::Ref(bytes)}));
      });
  cl.AddMethod(loader, "findLibrary", "(Ljava/lang/String;)Ljava/lang/String;", art::kAccProtected,
      [](Runtime& vm, Object*, Values args) {
        const auto name = EncodeUtf8(vm.NonNull(args[0].ref()).text, false);
        auto* libraries = vm.NativeLibraries();
        const auto path = libraries ? libraries->FindLibrary(name) : std::string{};
        return path.empty() ? Value{} : StringValue(vm, path);
      });
  cl.AddMethod(cls, "getClassLoader", "()Ljava/lang/ClassLoader;", 0,
      [system_loader](Runtime& vm, Object* self, Values) {
        const Class* type = self->represented_class;
        while (type->IsArray()) type = type->component;
        return type->dex ? system_loader(vm, nullptr, {}) : Value{};
      });
  const Builtin for_name = [](Runtime& vm, Object*, Values a) {
    return ClassForName(vm, a[0].ref(), a.size() == 1 || a[1].i());
  };
  cl.AddMethod(cls, "forName", "(Ljava/lang/String;)Ljava/lang/Class;", art::kAccStatic, for_name);
  cl.AddMethod(cls, "forName", "(Ljava/lang/String;ZLjava/lang/ClassLoader;)Ljava/lang/Class;", art::kAccStatic, for_name);
  cl.AddMethod(cls, "desiredAssertionStatus", "()Z", 0,
      [](Runtime&, Object*, Values) { return Value::Int(false); });
  cl.AddMethod(cls, "getPrimitiveClass", "(Ljava/lang/String;)Ljava/lang/Class;", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) {
        const auto name = EncodeUtf8(vm.NonNull(a[0].ref()).text);
        for (const char& descriptor : std::string_view("ZBSCIJFDV")) {
          auto& type = vm.linker.Resolve(std::string_view(&descriptor, 1));
          if (ClassName(type) == name) return Value::Ref(vm.ClassObject(type));
        }
        vm.Fail("Ljava/lang/ClassNotFoundException;", name);
      });
  cl.AddMethod(cls, "getSimpleName", "()Ljava/lang/String;", 0,
      [](Runtime& vm, Object* self, Values) { return StringValue(vm, SimpleClassName(*self->represented_class)); });
  cl.AddMethod(cls, "getCanonicalName", "()Ljava/lang/String;", 0,
      [](Runtime& vm, Object* self, Values) {
        const auto name = CanonicalClassName(vm, *self->represented_class);
        return name ? StringValue(vm, *name) : Value{};
      });
  cl.AddMethod(cls, "getTypeName", "()Ljava/lang/String;", 0, [](Runtime& vm, Object* self, Values) {
    const auto* type = self->represented_class;
    std::string dimensions;
    for (; type->IsArray(); type = type->component) dimensions += "[]";
    return StringValue(vm, ClassName(*type) + dimensions);
  });
  cl.AddMethod(cls, "getEnclosingMethod", "()Ljava/lang/reflect/Method;", 0,
      [](Runtime& vm, Object* self, Values) { return EnclosingMember(vm, *self->represented_class, false); });
  cl.AddMethod(cls, "getEnclosingConstructor", "()Ljava/lang/reflect/Constructor;", 0,
      [](Runtime& vm, Object* self, Values) { return EnclosingMember(vm, *self->represented_class, true); });
  cl.AddMethod(cls, "getEnclosingClass", "()Ljava/lang/Class;", 0, [](Runtime& vm, Object* self, Values) {
    const auto& type = *self->represented_class;
    if (const auto* method = EnclosingDexMethod(type)) {
      return Value::Ref(vm.ClassObject(vm.linker.Resolve(type.dex->GetMethodDeclaringClassDescriptorView(*method))));
    }
    auto* owner = DeclaringClass(vm, type);
    return owner ? Value::Ref(vm.ClassObject(*owner)) : Value{};
  });
  cl.AddMethod(cls, "getDeclaringClass", "()Ljava/lang/Class;", 0, [](Runtime& vm, Object* self, Values) {
    const auto& type = *self->represented_class;
    auto* owner = SimpleClassName(type).empty() ? nullptr : DeclaringClass(vm, type);
    return owner ? Value::Ref(vm.ClassObject(*owner)) : Value{};
  });
  cl.AddMethod(cls, "getDeclaredClasses", "()[Ljava/lang/Class;", 0, [](Runtime& vm, Object* self, Values) {
    const auto& type = *self->represented_class;
    auto* data = ClassSystemAnnotation(type, "Ldalvik/annotation/MemberClasses;");
    if (data) data = FindAnnotationValue(vm, *type.dex, data, "value");
    auto& array = vm.linker.Resolve("[Ljava/lang/Class;");
    return data ? ReadAnnotationValue(vm, *type.dex, data, array, 0) : Value::Ref(vm.NewArray(array, 0));
  });
  cl.AddMethod(cls, "isLocalClass", "()Z", 0, [](Runtime&, Object* self, Values) {
    const auto& type = *self->represented_class;
    const auto* method = EnclosingDexMethod(type);
    return Value::Int(method && type.dex->GetMethodNameView(*method) != "<clinit>" && !SimpleClassName(type).empty());
  });
  cl.AddMethod(cls, "getPackage", "()Ljava/lang/Package;", 0,
      [](Runtime& vm, Object* self, Values) {
        if (self->represented_class->IsPrimitive() || self->represented_class->IsArray()) return Value{};
        auto& type = vm.linker.Resolve("Ljava/lang/Package;");
        auto& method = vm.linker.FindMethod(type, "getPackage", "(Ljava/lang/Class;)Ljava/lang/Package;", true);
        return vm.Invoke(method, nullptr, std::array{Value::Ref(self)});
      });
  cl.AddMethod(cls, "getModifiers", "()I", 0, [](Runtime&, Object* self, Values) {
    return Value::Int(ClassModifiers(*self->represented_class));
  });
  cl.AddMethod(cls, "isAnonymousClass", "()Z", 0, [](Runtime&, Object* self, Values) {
    const auto& type = *self->represented_class;
    return Value::Int(ClassSystemAnnotation(type, "Ldalvik/annotation/InnerClass;") && SimpleClassName(type).empty());
  });
  cl.AddMethod(cls, "isMemberClass", "()Z", 0, [](Runtime&, Object* self, Values) {
    const auto& type = *self->represented_class;
    return Value::Int(ClassSystemAnnotation(type, "Ldalvik/annotation/EnclosingClass;") &&
                     !SimpleClassName(type).empty());
  });
  cl.AddMethod(cls, "getSuperclass", "()Ljava/lang/Class;", 0, [](Runtime& vm, Object* self, Values) {
    const Class& type = *self->represented_class;
    return Value::Ref(type.super && !type.IsInterface() ? vm.ClassObject(*type.super) : nullptr);
  });
  const auto parse_class_signature = [system_loader](Runtime& vm, Object* self, RootScope& roots) -> Object* {
    constexpr auto kParser = "Llibcore/reflect/GenericSignatureParser;";
    const auto& type = *self->represented_class;
    std::u16string signature = DecodeUtf8(type.builtin_generic_signature);
    if (signature.empty()) {
      const auto* annotation = ClassSystemAnnotation(type, "Ldalvik/annotation/Signature;");
      if (annotation) annotation = FindAnnotationValue(vm, *type.dex, annotation, "value");
      if (!annotation) return nullptr;
      const auto parts = roots.Hold(ReadAnnotationValue(vm, *type.dex, annotation,
          vm.linker.Resolve("[Ljava/lang/String;"), 0));
      for (auto* part : parts.ref()->ReferenceArray()) signature += vm.NonNull(part).text;
    }
    if (!vm.linker.HasClass(kParser)) return nullptr;
    const auto text = roots.Hold(vm.NewString(std::move(signature)));
    const auto loader = roots.Hold(system_loader(vm, nullptr, {}));
    auto& parser = vm.linker.Resolve(kParser);
    auto& constructor = vm.linker.FindMethod(parser, "<init>", "(Ljava/lang/ClassLoader;)V", false);
    auto* parsed = roots.Hold(vm.NewObject(parser, constructor, std::array{loader}));
    CallVirtual(vm, parsed, "parseForClass", "(Ljava/lang/reflect/GenericDeclaration;Ljava/lang/String;)V",
                std::array{Value::Ref(self), Value::Ref(text)});
    return parsed;
  };
  cl.AddMethod(cls, "getTypeParameters", "()[Ljava/lang/reflect/TypeVariable;", 0,
      [parse_class_signature](Runtime& vm, Object* self, Values) {
        constexpr auto signature = "[Ljava/lang/reflect/TypeVariable;";
        RootScope roots(vm);
        auto* parsed = parse_class_signature(vm, self, roots);
        if (!parsed) return Value::Ref(vm.NewArray(vm.linker.Resolve(signature), 0));
        return parsed->fields[vm.linker.FindField(*parsed->type, "formalTypeParameters", signature, false).slot];
      });
  cl.AddMethod(cls, "getGenericSuperclass", "()Ljava/lang/reflect/Type;", 0,
      [parse_class_signature](Runtime& vm, Object* self, Values) {
        const auto& type = *self->represented_class;
        if (!type.super || type.IsInterface()) return Value{};
        if (!type.fallback_boot_superclass.empty() && type.super->descriptor != type.superclass_descriptor)
          return Value::Ref(vm.ClassObject(*type.super));
        RootScope roots(vm);
        auto* parsed = parse_class_signature(vm, self, roots);
        if (!parsed) return Value::Ref(vm.ClassObject(*type.super));
        constexpr auto kType = "Ljava/lang/reflect/Type;";
        const auto superclass = parsed->fields[vm.linker.FindField(*parsed->type, "superclassType", kType, false).slot];
        auto& types = vm.linker.Resolve("Llibcore/reflect/Types;");
        return vm.Invoke(vm.linker.FindMethod(types, "getType", "(Ljava/lang/reflect/Type;)Ljava/lang/reflect/Type;",
                                             true), nullptr, std::array{superclass});
      });
  cl.AddMethod(cls, "getGenericInterfaces", "()[Ljava/lang/reflect/Type;", 0,
      [parse_class_signature](Runtime& vm, Object* self, Values) {
        RootScope roots(vm);
        auto* parsed = parse_class_signature(vm, self, roots);
        if (!parsed) return CallVirtual(vm, self, "getInterfaces", "()[Ljava/lang/Class;");
        const auto list = parsed->fields[vm.linker.FindField(*parsed->type,
            "interfaceTypes", "Llibcore/reflect/ListOfTypes;", false).slot];
        auto& types = vm.linker.Resolve("Llibcore/reflect/Types;");
        auto& get = vm.linker.FindMethod(types, "getTypeArray",
            "(Llibcore/reflect/ListOfTypes;Z)[Ljava/lang/reflect/Type;", true);
        return vm.Invoke(get, nullptr, std::array{list, Value::Int(false)});
      });
  cl.AddMethod(cls, "isAnnotationPresent", "(Ljava/lang/Class;)Z", 0,
      [](Runtime& vm, Object* self, Values a) {
        const Class& annotation = *vm.NonNull(a[0].ref()).represented_class;
        const Class* type = self->represented_class;
        if (HasClassAnnotation(*type, annotation.descriptor)) return Value::Int(true);
        if (HasClassAnnotation(annotation, "Ljava/lang/annotation/Inherited;")) {
          for (type = type->super; type; type = type->super) {
            if (HasClassAnnotation(*type, annotation.descriptor)) return Value::Int(true);
          }
        }
        return Value::Int(false);
      });
  cl.AddMethod(cls, "isAnnotation", "()Z", 0, [](Runtime&, Object* self, Values) {
    return Value::Int((self->represented_class->flags & art::kAccAnnotation) != 0);
  });
  for (const bool declared : {false, true}) {
    cl.AddMethod(cls, declared ? "getDeclaredAnnotations" : "getAnnotations", "()[Ljava/lang/annotation/Annotation;",
        art::kAccPublic, [declared](Runtime& vm, Object* self, Values) {
          const auto& type = *self->represented_class;
          return RuntimeAnnotations(vm, type, ClassAnnotations(type), !declared);
        });
    cl.AddMethod(cls, declared ? "getDeclaredAnnotation" : "getAnnotation",
        "(Ljava/lang/Class;)Ljava/lang/annotation/Annotation;", 0,
        [declared](Runtime& vm, Object* self, Values args) {
          auto& annotation = *vm.NonNull(args[0].ref()).represented_class;
          const bool inherited = !declared && HasClassAnnotation(annotation, "Ljava/lang/annotation/Inherited;");
          for (const Class* type = self->represented_class; type; type = inherited ? type->super : nullptr) {
            auto* data = ClassAnnotation(*type, annotation.descriptor, art::DexFile::DexVisibility::kRuntime);
            if (data) return MaterializeAnnotation(vm, *type->dex, data, annotation, 0);
          }
          return Value{};
        });
  }
  cl.AddMethod(cls, "getInterfaces", "()[Ljava/lang/Class;", 0, [](Runtime& vm, Object* self, Values) {
    const auto& interfaces = self->represented_class->interfaces;
    RootScope roots(vm);
    auto* array = roots.Hold(vm.NewArray(vm.linker.Resolve("[Ljava/lang/Class;"), interfaces.size()));
    for (size_t i = 0; i < interfaces.size(); ++i) array->SetReferenceElement(i, vm.ClassObject(*interfaces[i]));
    return Value::Ref(array);
  });
  cl.AddMethod(cls, "isInterface", "()Z", 0,
      [](Runtime&, Object* self, Values) { return Value::Int(self->represented_class->IsInterface()); });
  cl.AddMethod(cls, "isPrimitive", "()Z", 0,
      [](Runtime&, Object* self, Values) { return Value::Int(self->represented_class->IsPrimitive()); });
  cl.AddMethod(cls, "isEnum", "()Z", 0, [](Runtime&, Object* self, Values) {
    const Class& type = *self->represented_class;
    return Value::Int((type.flags & art::kAccEnum) && type.super && type.super->descriptor == "Ljava/lang/Enum;");
  });
  cl.AddMethod(cls, "getEnumConstants", "()[Ljava/lang/Object;", 0,
      [](Runtime& vm, Object* self, Values) { return EnumConstants(vm, *self->represented_class); });
  cl.AddMethod(cls, "asSubclass", "(Ljava/lang/Class;)Ljava/lang/Class;", 0,
      [](Runtime& vm, Object* self, Values a) {
        if (!vm.linker.IsAssignable(*vm.NonNull(a[0].ref()).represented_class, *self->represented_class)) {
          vm.Fail("Ljava/lang/ClassCastException;", self->represented_class->descriptor);
        }
        return Value::Ref(self);
      });
  cl.AddMethod(cls, "cast", "(Ljava/lang/Object;)Ljava/lang/Object;", 0,
      [](Runtime& vm, Object* self, Values a) {
        if (a[0].ref() && !vm.linker.IsAssignable(*self->represented_class, *a[0].ref()->type)) {
          vm.Fail("Ljava/lang/ClassCastException;", a[0].ref()->type->descriptor);
        }
        return a[0];
      });
  cl.AddMethod(cls, "newInstance", "()Ljava/lang/Object;", 0, [](Runtime& vm, Object* self, Values) {
    Class& type = *self->represented_class;
    const auto constructor = type.methods.find(MemberKey("<init>", "()V"));
    if (constructor == type.methods.end() || (type.flags & art::kAccAbstract)) {
      vm.Fail("Ljava/lang/InstantiationException;", type.descriptor);
    }
    CheckReflectiveAccess(vm, constructor->second);
    return Value::Ref(vm.NewObject(type, constructor->second, {}));
  });

  auto& accessible = cl.Define("Ljava/lang/reflect/AccessibleObject;", kObject);
  static constexpr std::string_view accessible_interfaces[]{"Ljava/lang/reflect/AnnotatedElement;"};
  accessible.optional_boot_interfaces = accessible_interfaces;
  cl.AddMethod(accessible, "setAccessible", "(Z)V", 0, [](Runtime&, Object* self, Values a) {
    self->payload = a[0];
    return Value{};
  });
  cl.AddMethod(accessible, "isAccessible", "()Z", 0,
      [](Runtime&, Object* self, Values) { return self->payload.Get(); });
  cl.AddMethod(accessible, "getAnnotations", "()[Ljava/lang/annotation/Annotation;", 0,
      [](Runtime& vm, Object* self, Values) {
        return CallVirtual(vm, self, "getDeclaredAnnotations", "()[Ljava/lang/annotation/Annotation;");
      });
  InstallFieldReflection(cl, cls);
  constexpr auto kExecutable = "Ljava/lang/reflect/Executable;";
  const auto executable_native = [&](std::string_view name, std::string_view signature, Builtin builtin) {
    cl.AddBootNative(kExecutable, name, signature, std::move(builtin));
  };
  const Builtin parameter_count = [](Runtime&, Object* self, Values) {
    return Value::Int(self->reflected_method->shorty.size() - 1);
  };
  const Builtin executable_modifiers = [](Runtime&, Object* self, Values) {
    return Value::Int(self->reflected_method->flags & art::kAccJavaFlagsMask);
  };
  const Builtin executable_type_parameters = [](Runtime& vm, Object* self, Values) {
    constexpr auto signature = "[Ljava/lang/reflect/TypeVariable;";
    if (!MethodSystemAnnotation(*self->reflected_method, "Ldalvik/annotation/Signature;"))
      return Value::Ref(vm.NewArray(vm.linker.Resolve(signature), 0));
    RootScope roots(vm);
    auto* info = roots.Hold(CallVirtual(vm, self, "getMethodOrConstructorGenericInfoInternal",
        "()Ljava/lang/reflect/Executable$GenericInfo;").ref());
    return info->fields[vm.linker.FindField(*info->type, "formalTypeParameters", signature, false).slot];
  };
  executable_native("getParameterCountInternal", "()I", parameter_count);
  executable_native("getParameterTypesInternal", "()[Ljava/lang/Class;", [](Runtime& vm, Object* self, Values args) {
    return self->reflected_method->shorty.size() == 1 ? Value{} : ReflectedParameterTypes(vm, self, args);
  });
  executable_native("getParameters0", "()[Ljava/lang/reflect/Parameter;", Void);
  executable_native("getMethodNameInternal", "()Ljava/lang/String;", [](Runtime& vm, Object* self, Values) {
    return StringValue(vm, self->reflected_method->name);
  });
  executable_native("getMethodReturnTypeInternal", "()Ljava/lang/Class;", [](Runtime& vm, Object* self, Values) {
    return Value::Ref(vm.ClassObject(ReturnType(vm, *self->reflected_method)));
  });
  executable_native("compareMethodParametersInternal", "(Ljava/lang/reflect/Method;)I",
      [](Runtime& vm, Object* self, Values args) {
        const std::string_view left = self->reflected_method->signature;
        const std::string_view right = vm.NonNull(args[0].ref()).reflected_method->signature;
        return Value::Int(left.substr(0, left.find(')')).compare(right.substr(0, right.find(')'))));
      });
  const Builtin is_annotation_present = [](Runtime& vm, Object* self, Values args) {
    const auto& annotation = *vm.NonNull(args[0].ref()).represented_class;
    return Value::Int(HasMethodAnnotation(*self->reflected_method, annotation.descriptor));
  };
  executable_native("isAnnotationPresentNative", "(Ljava/lang/Class;)Z", is_annotation_present);
  executable_native("getAnnotationNative", "(Ljava/lang/Class;)Ljava/lang/annotation/Annotation;",
      [](Runtime& vm, Object* self, Values args) {
        auto& annotation = *vm.NonNull(args[0].ref()).represented_class;
        const auto& method = *self->reflected_method;
        auto* data = RuntimeAnnotationData(*method.owner, MethodAnnotations(method), annotation.descriptor);
        return data ? MaterializeAnnotation(vm, *method.owner->dex, data, annotation, 0) : Value{};
      });
  executable_native("getDeclaredAnnotationsNative", "()[Ljava/lang/annotation/Annotation;",
      [](Runtime& vm, Object* self, Values) {
        const auto& method = *self->reflected_method;
        return RuntimeAnnotations(vm, *method.owner, MethodAnnotations(method));
      });
  executable_native("getParameterAnnotationsNative", "()[[Ljava/lang/annotation/Annotation;", ReadParameterAnnotations);
  cl.AddBootNative("Ljava/lang/reflect/Parameter;", "getAnnotationNative",
      "(Ljava/lang/reflect/Executable;ILjava/lang/Class;)Ljava/lang/annotation/Annotation;",
      [](Runtime& vm, Object*, Values args) {
        const auto& method = *vm.NonNull(args[0].ref()).reflected_method;
        auto& annotation = *vm.NonNull(args[2].ref()).represented_class;
        const auto* parameters = ParameterAnnotations(method);
        const auto index = static_cast<uint32_t>(args[1].i());
        if (!parameters || index >= parameters->size_) return Value{};
        const auto& dex = *method.owner->dex;
        const auto* set = dex.DataPointer<art::dex::AnnotationSetItem>(parameters->list_[index].annotations_off_);
        const auto* data = RuntimeAnnotationData(*method.owner, set, annotation.descriptor);
        return data ? MaterializeAnnotation(vm, dex, data, annotation, 0) : Value{};
      });
  executable_native("getSignatureAnnotation", "()[Ljava/lang/String;", [](Runtime& vm, Object* self, Values) {
    const auto& method = *self->reflected_method;
    const auto* data = MethodSystemAnnotation(method, "Ldalvik/annotation/Signature;");
    if (data) data = FindAnnotationValue(vm, *method.owner->dex, data, "value");
    return data ? ReadAnnotationValue(vm, *method.owner->dex, data, vm.linker.Resolve("[Ljava/lang/String;"), 0)
                : Value{};
  });
  auto& constructor = cl.Define("Ljava/lang/reflect/Constructor;", kExecutable, art::kAccFinal);
  constructor.fallback_boot_superclass = "Ljava/lang/reflect/AccessibleObject;";
  constructor.builtin_generic_signature = "<T:Ljava/lang/Object;>Ljava/lang/reflect/Executable;";
  for (bool declared : {false, true}) {
    cl.AddMethod(cls, declared ? "getDeclaredConstructor" : "getConstructor",
        "([Ljava/lang/Class;)Ljava/lang/reflect/Constructor;", 0,
        [declared](Runtime& vm, Object* self, Values a) {
          Class& type = *self->represented_class;
          auto signature = ReflectParameters(vm, a[0].ref()) + "V";
          const auto method = type.methods.find(MemberKey("<init>", signature));
          if (method == type.methods.end() || (!declared && !IsPublic(method->second))) {
            vm.Fail("Ljava/lang/NoSuchMethodException;", type.descriptor + signature);
          }
          return Value::Ref(vm.NewReflectedMethod(method->second));
        });
    cl.AddMethod(cls, declared ? "getDeclaredConstructors" : "getConstructors",
        "()[Ljava/lang/reflect/Constructor;", 0, [declared](Runtime& vm, Object* self, Values) {
          std::vector<Method*> methods;
          for (auto& [key, method] : self->represented_class->methods) {
            if (method.name == "<init>" && (declared || IsPublic(method))) methods.push_back(&method);
          }
          RootScope roots(vm);
          auto* result = roots.Hold(vm.NewArray(vm.linker.Resolve("[Ljava/lang/reflect/Constructor;"), methods.size()));
          for (size_t i = 0; i < methods.size(); ++i) {
            result->SetReferenceElement(i, vm.NewReflectedMethod(*methods[i]));
          }
          return Value::Ref(result);
        });
  }
  cl.AddMethod(constructor, "getParameterTypes", "()[Ljava/lang/Class;", 0, ReflectedParameterTypes);
  cl.AddMethod(constructor, "getExceptionTypes", "()[Ljava/lang/Class;", 0, ReadMethodExceptions);
  cl.AddMethod(constructor, "getParameterAnnotations", "()[[Ljava/lang/annotation/Annotation;", 0, ReadParameterAnnotations);
  cl.AddMethod(constructor, "getParameterCount", "()I", 0, parameter_count);
  cl.AddMethod(constructor, "getModifiers", "()I", 0, executable_modifiers);
  cl.AddMethod(constructor, "getTypeParameters", "()[Ljava/lang/reflect/TypeVariable;", 0, executable_type_parameters);
  cl.AddMethod(constructor, "newInstance", "([Ljava/lang/Object;)Ljava/lang/Object;", 0,
      [](Runtime& vm, Object* self, Values a) {
        Method& method = *self->reflected_method;
        Class& type = *method.owner;
        if (!self->payload.Get().i()) CheckReflectiveAccess(vm, method);
        if (type.flags & art::kAccAbstract) vm.Fail("Ljava/lang/InstantiationException;", type.descriptor);
        if (type.flags & art::kAccEnum) vm.Fail("Ljava/lang/IllegalArgumentException;", type.descriptor);
        const auto arguments = ReflectArguments(vm, method, a[0].ref());
        vm.linker.Initialize(type);
        try {
          return Value::Ref(vm.NewObject(type, method, arguments, /*reflected_constructor=*/true));
        } catch (const ManagedException&) {
          Object* cause = vm.exception;
          vm.exception = vm.MakeException("Ljava/lang/reflect/InvocationTargetException;", {});
          vm.exception->payload = Value::Ref(cause);
          throw;
        }
      });
  cl.AddMethod(constructor, "getDeclaringClass", "()Ljava/lang/Class;", 0, [](Runtime& vm, Object* self, Values) {
    return Value::Ref(vm.ClassObject(*self->reflected_method->owner));
  });

  auto& method_type = cl.Define("Ljava/lang/reflect/Method;", kExecutable, art::kAccFinal);
  method_type.fallback_boot_superclass = "Ljava/lang/reflect/AccessibleObject;";
  cl.AddMethod(method_type, "getParameterTypes", "()[Ljava/lang/Class;", 0, ReflectedParameterTypes);
  cl.AddMethod(method_type, "getExceptionTypes", "()[Ljava/lang/Class;", 0, ReadMethodExceptions);
  cl.AddMethod(method_type, "getParameterAnnotations", "()[[Ljava/lang/annotation/Annotation;", 0, ReadParameterAnnotations);
  cl.AddMethod(method_type, "getParameterCount", "()I", 0, parameter_count);
  cl.AddMethod(method_type, "getTypeParameters", "()[Ljava/lang/reflect/TypeVariable;", 0, executable_type_parameters);
  cl.AddMethod(method_type, "getDeclaringClass", "()Ljava/lang/Class;", 0, [](Runtime& vm, Object* self, Values) {
    return Value::Ref(vm.ClassObject(*self->reflected_method->owner));
  });
  cl.AddMethod(method_type, "getName", "()Ljava/lang/String;", 0,
      [](Runtime& vm, Object* self, Values) { return StringValue(vm, self->reflected_method->name); });
  cl.AddMethod(method_type, "getReturnType", "()Ljava/lang/Class;", 0, [](Runtime& vm, Object* self, Values) {
    return Value::Ref(vm.ClassObject(ReturnType(vm, *self->reflected_method)));
  });
  cl.AddMethod(method_type, "getGenericReturnType", "()Ljava/lang/reflect/Type;", 0,
      [](Runtime& vm, Object* self, Values) {
        const auto& method = *self->reflected_method;
        if (!MethodSystemAnnotation(method, "Ldalvik/annotation/Signature;"))
          return Value::Ref(vm.ClassObject(ReturnType(vm, method)));
        RootScope roots(vm);
        auto* info = roots.Hold(CallVirtual(vm, self, "getMethodOrConstructorGenericInfoInternal",
            "()Ljava/lang/reflect/Executable$GenericInfo;").ref());
        constexpr auto kType = "Ljava/lang/reflect/Type;";
        const auto value = info->fields[vm.linker.FindField(*info->type, "genericReturnType", kType, false).slot];
        auto& types = vm.linker.Resolve("Llibcore/reflect/Types;");
        return vm.Invoke(vm.linker.FindMethod(types, "getType", "(Ljava/lang/reflect/Type;)Ljava/lang/reflect/Type;",
                                             true), nullptr, std::array{value});
      });
  cl.AddMethod(method_type, "getDefaultValue", "()Ljava/lang/Object;", 0,
      [](Runtime& vm, Object* self, Values) { return ReflectionDefaultValue(vm, *self->reflected_method); });
  cl.AddMethod(method_type, "isDefault", "()Z", 0, [](Runtime&, Object* self, Values) {
    const auto& method = *self->reflected_method;
    return Value::Int(method.owner->IsInterface() && IsPublic(method) &&
                      !(method.flags & (art::kAccStatic | art::kAccAbstract)));
  });
  cl.AddMethod(method_type, "equals", "(Ljava/lang/Object;)Z", 0,
      [](Runtime&, Object* self, Values args) {
        auto* other = args[0].ref();
        return Value::Int(other && other->type == self->type && other->reflected_method == self->reflected_method);
      });
  cl.AddMethod(method_type, "hashCode", "()I", 0, [](Runtime&, Object* self, Values) {
    const auto& method = *self->reflected_method;
    const auto hash = std::hash<std::string_view>{};
    return Value::Int(static_cast<int32_t>(hash(method.owner->descriptor) ^ hash(method.name)));
  });
  cl.AddMethod(cls, "getDeclaredMethods", "()[Ljava/lang/reflect/Method;", 0,
      [](Runtime& vm, Object* self, Values) {
        auto& methods = self->represented_class->methods;
        const auto is_method = [](const auto& entry) { return !entry.second.name.starts_with('<'); };
        RootScope roots(vm);
        auto* result = roots.Hold(vm.NewArray(vm.linker.Resolve("[Ljava/lang/reflect/Method;"),
                                            std::ranges::count_if(methods, is_method)));
        size_t i = 0;
        for (auto& [key, method] : methods) {
          if (method.name.starts_with('<')) continue;
          result->SetReferenceElement(i++, vm.NewReflectedMethod(method));
        }
        return Value::Ref(result);
      });
  cl.AddMethod(cls, "getMethods", "()[Ljava/lang/reflect/Method;", 0,
      [](Runtime& vm, Object* self, Values) { return PublicMethods(vm, *self->represented_class); });
  cl.AddBootNative("Ljava/lang/reflect/Proxy;", "getProxyClass0",
      "(Ljava/lang/ClassLoader;[Ljava/lang/Class;)Ljava/lang/Class;", ProxyClass);
  cl.AddBootNative("Ljava/lang/reflect/Proxy;", "isEmbeddedProxyClass", "(Ljava/lang/Class;)Z",
      [](Runtime& vm, Object*, Values args) {
        const auto& type = *vm.NonNull(args[0].ref()).represented_class;
        return Value::Int(!type.dex && (type.flags & art::kAccClassIsProxy));
      });
  cl.AddMethod(method_type, "isAnnotationPresent", "(Ljava/lang/Class;)Z", 0, is_annotation_present);
  cl.AddMethod(method_type, "getModifiers", "()I", 0, executable_modifiers);
  for (const bool declared : {false, true}) {
    cl.AddMethod(cls, declared ? "getDeclaredMethod" : "getMethod",
        "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;", 0,
        [declared](Runtime& vm, Object* self, Values a) {
        Class& type = *self->represented_class;
        const auto name = EncodeUtf8(vm.NonNull(a[0].ref()).text);
        const auto parameters = ReflectParameters(vm, a[1].ref());
        auto* match = name.starts_with('<') ? nullptr : FindReflectedMethod(type, name, parameters, declared);
        if (!match) vm.Fail("Ljava/lang/NoSuchMethodException;", type.descriptor + "->" + name + parameters);
        return Value::Ref(vm.NewReflectedMethod(*match));
      });
  }
  cl.AddMethod(method_type, "invoke", "(Ljava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;", 0,
      [](Runtime& vm, Object* self, Values a) {
        auto& method = *self->reflected_method;
        if (!self->payload.Get().i()) CheckReflectiveAccess(vm, method);
        Object* receiver = method.IsStatic() ? nullptr : &vm.NonNull(a[0].ref());
        if (receiver && !vm.linker.IsAssignable(*method.owner, *receiver->type)) {
          vm.Fail("Ljava/lang/IllegalArgumentException;", "Receiver is not an instance of the declaring class");
        }
        const auto arguments = ReflectArguments(vm, method, a[1].ref());
        Method& target = receiver ? vm.linker.VirtualMethod(*receiver->type, method) : method;
        if (method.IsStatic()) vm.linker.Initialize(*method.owner);
        return vm.ReflectiveCall(method.shorty.front(), [&] {
          return vm.Invoke(target, receiver, arguments);
        });
      });
}

void InstallObject(Runtime& vm) {
  auto& cl = vm.linker;
  auto& object = cl.Define(kObject, {});
  cl.AddMethod(object, "<init>", "()V", 0, Void);
  cl.AddMethod(object, "finalize", "()V", art::kAccProtected, Void);
  cl.AddMethod(object, "getClass", "()Ljava/lang/Class;", 0,
      [](Runtime& vm, Object* self, Values) { return Value::Ref(vm.ClassObject(*self->type)); });
  cl.AddMethod(object, "equals", "(Ljava/lang/Object;)Z", 0,
      [](Runtime&, Object* self, Values args) { return Value::Int(self == args[0].ref()); });
  cl.AddMethod(object, "hashCode", "()I", 0,
      [](Runtime&, Object* self, Values) { return Value::Int(IdentityHash(self)); });
  for (const bool all : {false, true}) {
    cl.AddMethod(object, all ? "notifyAll" : "notify", "()V", art::kAccFinal,
        [all](Runtime& vm, Object* self, Values) {
          if (!vm.HoldsMonitor(*self)) vm.Fail("Ljava/lang/IllegalMonitorStateException;");
          vm.NotifyWaiters(*self, all);
          return Value{};
        });
  }
  for (const auto* signature : {"()V", "(J)V", "(JI)V"}) {
    cl.AddMethod(object, "wait", signature, art::kAccFinal, [](Runtime& vm, Object* self, Values args) {
      const int64_t millis = args.empty() ? 0 : args[0].j();
      const int32_t nanos = args.size() == 2 ? args[1].i() : 0;
      if (millis < 0 || nanos < 0 || nanos > 999'999) vm.Fail("Ljava/lang/IllegalArgumentException;");
      if (!vm.HoldsMonitor(*self)) vm.Fail("Ljava/lang/IllegalMonitorStateException;");
      auto& thread = vm.linker.Resolve("Ljava/lang/Thread;");
      if (vm.Invoke(vm.linker.FindMethod(thread, "interrupted", "()Z", true), nullptr, {}).i()) {
        vm.Fail("Ljava/lang/InterruptedException;");
      }
      const auto duration = std::min<int64_t>(millis, (INT64_MAX - nanos) / 1'000'000) * 1'000'000 + nanos;
      const auto timeout = duration ? std::optional(duration) : std::nullopt;
      if (!vm.WaitOnMonitor(*self, timeout)) return Value{};
      if (vm.Invoke(vm.linker.FindMethod(thread, "interrupted", "()Z", true), nullptr, {}).i()) {
        vm.Fail("Ljava/lang/InterruptedException;");
      }
      return Value{};
    });
  }
  cl.AddMethod(object, "toString", "()Ljava/lang/String;", 0,
      [](Runtime& vm, Object* self, Values) {
        return StringValue(vm, ClassName(*self->type) + "@" + Hex(static_cast<uint32_t>(IdentityHash(self))));
      });
  cl.AddMethod(object, "clone", "()Ljava/lang/Object;", art::kAccProtected,
      [](Runtime& vm, Object* self, Values) {
        if (!vm.linker.IsAssignable(vm.linker.Resolve("Ljava/lang/Cloneable;"), *self->type)) {
          vm.Fail("Ljava/lang/CloneNotSupportedException;", self->type->descriptor);
        }
        const bool array = self->type->IsArray();
        Object* copy = array ? vm.NewArray(*self->type, self->ArrayLength()) : vm.heap.Allocate(vm, *self->type);
        // The clone is still young while its state is copied.
        std::ranges::copy(self->fields, copy->fields.begin());
        if (array) vm.CopyArrayElements(*copy, 0, *self, 0, self->ArrayLength());
        else copy->native_values = self->native_values;
        copy->SetText(self->text);
        copy->payload = self->payload;
        return Value::Ref(copy);
      });

  auto& cls = cl.Define("Ljava/lang/Class;", kObject, art::kAccFinal, {"Ljava/io/Serializable;"});
  cls.builtin_generic_signature = "<T:Ljava/lang/Object;>Ljava/lang/Object;Ljava/io/Serializable;"
      "Ljava/lang/reflect/AnnotatedElement;Ljava/lang/reflect/GenericDeclaration;Ljava/lang/reflect/Type;";
  cl.AddMethod(cls, "getName", "()Ljava/lang/String;", 0,
      [](Runtime& vm, Object* self, Values) { return StringValue(vm, ClassName(*self->represented_class)); });
  cl.AddMethod(cls, "getComponentType", "()Ljava/lang/Class;", 0,
      [](Runtime& vm, Object* self, Values) {
        auto* component = self->represented_class->component;
        return Value::Ref(component ? vm.ClassObject(*component) : nullptr);
      });
  cl.AddMethod(cls, "isArray", "()Z", 0,
      [](Runtime&, Object* self, Values) { return Value::Int(self->represented_class->IsArray()); });
  cl.AddMethod(cls, "isInstance", "(Ljava/lang/Object;)Z", 0,
      [](Runtime& vm, Object* self, Values args) {
        const Object* obj = args[0].ref();
        return Value::Int(obj && vm.linker.IsAssignable(*self->represented_class, *obj->type));
      });
  cl.AddMethod(cls, "isAssignableFrom", "(Ljava/lang/Class;)Z", 0,
      [](Runtime& vm, Object* self, Values args) {
        return Value::Int(vm.linker.IsAssignable(*self->represented_class,
            *vm.NonNull(args[0].ref()).represented_class));
      });
  InstallReflection(vm, cls);

  for (char primitive : std::string_view("VZBCSIJFD")) cl.Define(std::string(1, primitive), {});
  cl.Define("Ljava/lang/Cloneable;", kObject, kInterface);
  cl.Define("Ljava/io/Serializable;", kObject, kInterface);
  auto& close = cl.Define("Ljava/lang/AutoCloseable;", kObject, kInterface);
  cl.AddMethod(close, "close", "()V", art::kAccAbstract);
  auto& io_close = cl.Define("Ljava/io/Closeable;", kObject, kInterface, {"Ljava/lang/AutoCloseable;"});
  cl.AddMethod(io_close, "close", "()V", art::kAccAbstract);
  auto& comparable = cl.Define("Ljava/lang/Comparable;", kObject, kInterface);
  comparable.builtin_generic_signature = "<T:Ljava/lang/Object;>Ljava/lang/Object;";
  cl.AddMethod(comparable, "compareTo", "(Ljava/lang/Object;)I", art::kAccAbstract);
  auto& seq = cl.Define("Ljava/lang/CharSequence;", kObject, kInterface);
  cl.AddMethod(seq, "length", "()I", art::kAccAbstract);
  cl.AddMethod(seq, "charAt", "(I)C", art::kAccAbstract);
  cl.AddMethod(seq, "subSequence", "(II)Ljava/lang/CharSequence;", art::kAccAbstract);
  cl.AddMethod(seq, "isEmpty", "()Z", 0, [](Runtime& vm, Object* self, Values) {
    return Value::Int(CallVirtual(vm, self, "length", "()I").i() == 0);
  });
}

void InstallThrowable(Runtime& vm) {
  auto& cl = vm.linker;
  constexpr std::string_view throwable = "Ljava/lang/Throwable;";
  auto& base = cl.Define(throwable, kObject);
  auto& cause_assigned = cl.AddField(base, "causeAssigned", "Z", false);
  const auto& stack = cl.AddField(base, "stackTrace", "[Ljava/lang/StackTraceElement;", false);
  const auto define = [&](std::string_view name, std::string_view parent) -> Class& {
    Class& cls = name == throwable ? base : cl.Define(name, parent);
    cl.AddMethod(cls, "<init>", "()V", 0, [](Runtime& vm, Object* self, Values) {
      vm.CaptureThrowableStack(*self);
      return Value{};
    });
    cl.AddMethod(cls, "<init>", "(Ljava/lang/String;)V", 0,
        [](Runtime& vm, Object* self, Values args) {
          if (args[0].ref()) self->SetText(args[0].ref()->text);
          vm.CaptureThrowableStack(*self);
          return Value{};
        });
    cl.AddMethod(cls, "<init>", "(Ljava/lang/String;Ljava/lang/Throwable;)V", 0,
        [&cause_assigned](Runtime& vm, Object* self, Values args) {
          if (args[0].ref()) self->SetText(args[0].ref()->text);
          self->payload = args[1];
          self->fields[cause_assigned.slot] = Value::Int(1);
          vm.CaptureThrowableStack(*self);
          return Value{};
        });
    cl.AddMethod(cls, "<init>", "(Ljava/lang/Throwable;)V", 0,
        [&cause_assigned](Runtime& vm, Object* self, Values args) {
          if (args[0].ref()) self->SetText(JavaText(vm, args[0].ref()));
          self->payload = args[0];
          self->fields[cause_assigned.slot] = Value::Int(1);
          vm.CaptureThrowableStack(*self);
          return Value{};
        });
    return cls;
  };
  constexpr std::string_view exception = "Ljava/lang/Exception;";
  constexpr std::string_view runtime = "Ljava/lang/RuntimeException;";
  constexpr std::string_view bad_argument = "Ljava/lang/IllegalArgumentException;";
  constexpr std::string_view bad_index = "Ljava/lang/IndexOutOfBoundsException;";
  constexpr std::string_view error = "Ljava/lang/Error;";
  constexpr std::string_view linkage = "Ljava/lang/LinkageError;";
  constexpr std::string_view incompatible = "Ljava/lang/IncompatibleClassChangeError;";
  define(throwable, kObject);
  cl.AddMethod(base, "getMessage", "()Ljava/lang/String;", 0,
      [](Runtime& vm, Object* self, Values) { return self->text.empty() ? Value{} : StringValue(vm, self->text); });
  cl.AddMethod(base, "getLocalizedMessage", "()Ljava/lang/String;", 0,
      [](Runtime& vm, Object* self, Values) { return CallVirtual(vm, self, "getMessage", "()Ljava/lang/String;"); });
  cl.AddMethod(base, "getCause", "()Ljava/lang/Throwable;", 0,
      [](Runtime&, Object* self, Values) { return self->payload.Get(); });
  cl.AddMethod(base, "initCause", "(Ljava/lang/Throwable;)Ljava/lang/Throwable;", 0,
      [&cause_assigned](Runtime& vm, Object* self, Values a) {
        if (self->fields[cause_assigned.slot].i() || self->payload.ref()) {
          vm.Fail("Ljava/lang/IllegalStateException;", "Cannot overwrite cause");
        }
        if (a[0].ref() == self) vm.Fail("Ljava/lang/IllegalArgumentException;", "Self-causation");
        self->payload = a[0];
        self->fields[cause_assigned.slot] = Value::Int(1);
        return Value::Ref(self);
      });
  cl.AddMethod(base, "toString", "()Ljava/lang/String;", 0,
      [](Runtime& vm, Object* self, Values) {
        const std::string name = ClassName(*self->type);
        return StringValue(vm, self->text.empty() ? DecodeUtf8(name) : DecodeUtf8(name + ": ") + self->text);
      });
  constexpr auto suppression_flags = art::kAccPublic | art::kAccFinal | art::kAccSynchronized;
  cl.AddMethod(base, "addSuppressed", "(Ljava/lang/Throwable;)V", suppression_flags,
      [](Runtime& vm, Object* self, Values args) {
        if (&vm.NonNull(args[0].ref()) == self) vm.Fail("Ljava/lang/IllegalArgumentException;", "Self-suppression");
        self->AppendNativeValue(args[0]);
        return Value{};
      });
  cl.AddMethod(base, "getSuppressed", "()[Ljava/lang/Throwable;", suppression_flags,
      [](Runtime& vm, Object* self, Values) {
        auto* array = vm.NewArray(vm.linker.Resolve("[Ljava/lang/Throwable;"), self->native_values.size());
        for (size_t i = 0; i < self->native_values.size(); ++i) {
          array->SetReferenceElement(i, self->native_values[i].ref());
        }
        return Value::Ref(array);
      });
  const Builtin print_stack = [&stack](Runtime& vm, Object* self, Values a) {
    Object* stream = nullptr;
    if (a.empty()) {
      auto& system = vm.linker.Resolve("Ljava/lang/System;");
      vm.linker.Initialize(system);
      stream = vm.linker.FindField(system, "err", "Ljava/io/PrintStream;", true).value.ref();
    } else {
      stream = a[0].ref();
    }
    vm.NonNull(stream);
    const auto print = [&](std::u16string line) {
      CallVirtual(vm, stream, "println", "(Ljava/lang/String;)V", std::array{StringValue(vm, std::move(line))});
    };
    std::unordered_set<Object*> seen;
    for (auto* current = self; current; current = current->payload.ref()) {
      const auto message = JavaText(vm, current);
      if (!seen.insert(current).second) {
        print(u"[CIRCULAR REFERENCE: " + message + u"]");
        break;
      }
      print(current == self ? message : u"Caused by: " + message);
      if (const auto* trace = current->fields[stack.slot].ref()) {
        for (auto* element : trace->ReferenceArray()) print(u"\tat " + JavaText(vm, element));
      } else if (current->exception_stack) {
        for (const auto& [method, pc] : *current->exception_stack) {
          print(DecodeUtf8("\tat " + method->QualifiedName() + " @ dex pc " + std::to_string(pc)));
        }
      }
    }
    return Value{};
  };
  cl.AddMethod(base, "printStackTrace", "()V", 0, print_stack);
  cl.AddMethod(base, "printStackTrace", "(Ljava/io/PrintStream;)V", 0, print_stack);
  cl.AddMethod(base, "printStackTrace", "(Ljava/io/PrintWriter;)V", 0, print_stack);
  cl.AddMethod(base, "setStackTrace", "([Ljava/lang/StackTraceElement;)V", 0,
      [&stack](Runtime& vm, Object* self, Values a) {
        auto& trace = vm.NonNull(a[0].ref());
        for (auto* element : trace.ReferenceArray()) vm.NonNull(element);
        auto* copy = vm.NewArray(*trace.type, trace.ArrayLength());
        vm.CopyArrayElements(*copy, 0, trace, 0, trace.ArrayLength());
        self->SetField(stack.slot, Value::Ref(copy));
        return Value{};
      });
  cl.AddMethod(base, "getStackTrace", "()[Ljava/lang/StackTraceElement;", 0,
      [&stack](Runtime& vm, Object* self, Values) {
        if (auto* trace = self->fields[stack.slot].ref()) {
          auto* copy = vm.NewArray(*trace->type, trace->ArrayLength());
          vm.CopyArrayElements(*copy, 0, *trace, 0, trace->ArrayLength());
          return Value::Ref(copy);
        }
        if (self->exception_stack) return StackTraceArray(vm, *self->exception_stack);
        return StackTraceArray(vm, {});
      });
  define(exception, throwable);
  define(runtime, exception);
  define("Ljava/io/IOException;", exception);
  define("Ljava/io/FileNotFoundException;", "Ljava/io/IOException;");
  define("Ljava/io/UnsupportedEncodingException;", "Ljava/io/IOException;");
  define("Ljava/lang/InterruptedException;", exception);
  define("Ljava/lang/IllegalThreadStateException;", bad_argument);
  define("Ljava/util/concurrent/ExecutionException;", exception);
  define("Ljava/util/concurrent/TimeoutException;", exception);
  define("Ljava/util/concurrent/RejectedExecutionException;", runtime);
  define("Ljava/lang/ReflectiveOperationException;", exception);
  define("Ljava/lang/ClassNotFoundException;", "Ljava/lang/ReflectiveOperationException;");
  define("Ljava/lang/NoSuchMethodException;", "Ljava/lang/ReflectiveOperationException;");
  define("Ljava/lang/NoSuchFieldException;", "Ljava/lang/ReflectiveOperationException;");
  define("Ljava/lang/IllegalAccessException;", "Ljava/lang/ReflectiveOperationException;");
  auto& invocation_target = define("Ljava/lang/reflect/InvocationTargetException;",
                                   "Ljava/lang/ReflectiveOperationException;");
  cl.AddMethod(invocation_target, "getTargetException", "()Ljava/lang/Throwable;", 0,
      [](Runtime&, Object* self, Values) { return self->payload.Get(); });
  define("Ljava/lang/CloneNotSupportedException;", exception);
  define("Ljava/lang/InstantiationException;", "Ljava/lang/ReflectiveOperationException;");
  define("Landroid/os/RemoteException;", exception);
  for (auto type : {"Ljava/lang/ArithmeticException;", "Ljava/lang/NullPointerException;",
      "Ljava/lang/ClassCastException;", "Ljava/lang/ArrayStoreException;", "Ljava/lang/SecurityException;",
      "Ljava/security/ProviderException;",
      "Ljava/lang/IllegalStateException;", "Ljava/lang/IllegalMonitorStateException;",
      "Ljava/lang/UnsupportedOperationException;", "Ljava/lang/NegativeArraySizeException;",
      "Ljava/util/NoSuchElementException;", "Ljava/util/ConcurrentModificationException;"}) define(type, runtime);
  define(bad_argument, runtime);
  define("Ljava/util/concurrent/CancellationException;", "Ljava/lang/IllegalStateException;");
  define("Ljava/lang/NumberFormatException;", bad_argument);
  define("Ljava/util/regex/PatternSyntaxException;", bad_argument);
  define("Ljava/nio/charset/UnsupportedCharsetException;", bad_argument);
  constexpr auto format_exception = "Ljava/util/IllegalFormatException;";
  define(format_exception, bad_argument);
  define("Ljava/util/FormatterClosedException;", "Ljava/lang/IllegalStateException;");
  for (auto type : {"Ljava/util/UnknownFormatConversionException;", "Ljava/util/MissingFormatArgumentException;",
      "Ljava/util/IllegalFormatConversionException;", "Ljava/util/IllegalFormatCodePointException;"}) {
    define(type, format_exception);
  }
  define(bad_index, runtime);
  define("Ljava/lang/ArrayIndexOutOfBoundsException;", bad_index);
  define("Ljava/lang/StringIndexOutOfBoundsException;", bad_index);
  define(error, throwable);
  define("Ljava/lang/AssertionError;", error);
  define("Ljava/lang/VirtualMachineError;", error);
  define("Ljava/lang/OutOfMemoryError;", "Ljava/lang/VirtualMachineError;");
  define("Ljava/lang/StackOverflowError;", "Ljava/lang/VirtualMachineError;");
  define(linkage, error);
  define(incompatible, linkage);
  for (auto type : {"Ljava/lang/NoClassDefFoundError;", "Ljava/lang/VerifyError;",
      "Ljava/lang/UnsatisfiedLinkError;", "Ljava/lang/ExceptionInInitializerError;",
      "Ljava/lang/ClassCircularityError;"}) define(type, linkage);
  for (auto type : {"Ljava/lang/AbstractMethodError;", "Ljava/lang/IllegalAccessError;",
      "Ljava/lang/NoSuchMethodError;", "Ljava/lang/NoSuchFieldError;",
      "Ljava/lang/InstantiationError;"}) define(type, incompatible);
}

bool IsWhitespace(int32_t ch) {
  return (ch >= 9 && ch <= 13) || (ch >= 0x1c && ch <= 0x20) || ch == 0x1680 ||
         (ch >= 0x2000 && ch <= 0x200a && ch != 0x2007) || ch == 0x2028 || ch == 0x2029 ||
         ch == 0x205f || ch == 0x3000;
}

std::u16string_view Substring(Runtime& vm, const Object& self, int32_t from, int32_t to) {
  if (from < 0 || from > to || static_cast<size_t>(to) > self.text.size()) {
    vm.Fail("Ljava/lang/StringIndexOutOfBoundsException;");
  }
  return std::u16string_view(self.text).substr(from, to - from);
}

std::u16string CodePoint(int32_t ch) {
  if (ch >= 0 && ch <= 0xffff) return std::u16string(1, ch);
  if (ch < 0x10000 || ch > 0x10ffff) return {};
  ch -= 0x10000;
  return {static_cast<char16_t>(0xd800 | (ch >> 10)), static_cast<char16_t>(0xdc00 | (ch & 0x3ff))};
}

uint32_t ReadCodePoint(std::u16string_view text, size_t& i) {
  const uint32_t first = text[i++];
  if (first >= 0xd800 && first <= 0xdbff && i < text.size() && text[i] >= 0xdc00 && text[i] <= 0xdfff) {
    return 0x10000 + ((first - 0xd800) << 10) + (text[i++] - 0xdc00);
  }
  return first;
}

std::string EncodeString(std::u16string_view text, Encoding encoding) {
  std::string bytes;
  if (encoding == Encoding::Utf8) {
    std::u16string sanitized;
    sanitized.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
      const size_t start = i;
      const auto cp = ReadCodePoint(text, i);
      if (cp >= 0xd800 && cp <= 0xdfff) sanitized += u'?';
      else sanitized.append(text.substr(start, i - start));
    }
    return EncodeUtf8(sanitized, false);
  }
  if (encoding == Encoding::Ascii || encoding == Encoding::Latin1) {
    const uint32_t limit = encoding == Encoding::Ascii ? 0x7f : 0xff;
    bytes.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
      const auto cp = ReadCodePoint(text, i);
      bytes += cp <= limit ? static_cast<char>(cp) : '?';
    }
    return bytes;
  }
  if (encoding == Encoding::Utf32 || encoding == Encoding::Utf32Le || encoding == Encoding::Utf32Be) {
    const bool little = encoding == Encoding::Utf32Le;
    for (size_t i = 0; i < text.size();) {
      auto scalar = ReadCodePoint(text, i);
      if (scalar >= 0xd800 && scalar <= 0xdfff) scalar = 0xfffd;
      for (unsigned octet = 0; octet < 4; ++octet)
        bytes.push_back(static_cast<char>(scalar >> (8 * (little ? octet : 3 - octet))));
    }
    return bytes;
  }
  const bool little = encoding == Encoding::Utf16Le;
  const auto append = [&](uint16_t unit) {
    bytes.push_back(static_cast<char>(unit >> (little ? 0 : 8)));
    bytes.push_back(static_cast<char>(unit >> (little ? 8 : 0)));
  };
  if (!text.empty() && encoding == Encoding::Utf16) append(0xfeff);
  for (size_t i = 0; i < text.size();) {
    const size_t start = i;
    const auto cp = ReadCodePoint(text, i);
    if (cp >= 0xd800 && cp <= 0xdfff) append(0xfffd);
    else for (char16_t ch : text.substr(start, i - start)) append(ch);
  }
  return bytes;
}

std::u16string DecodeString(std::span<const uint8_t> bytes, Encoding encoding) {
  const auto byte = [&](size_t i) { return bytes[i]; };
  std::u16string text;
  if (encoding == Encoding::Ascii || encoding == Encoding::Latin1) {
    for (size_t i = 0; i < bytes.size(); ++i) {
      const auto value = byte(i);
      text += encoding == Encoding::Ascii && value >= 128 ? u'\ufffd' : char16_t(value);
    }
    return text;
  }
  if (encoding == Encoding::Utf8) {
    for (size_t i = 0; i < bytes.size();) {
      const uint32_t first = byte(i++);
      if (first < 128) {
        text += static_cast<char16_t>(first);
        continue;
      }
      const int length = first >= 0xf0 && first <= 0xf4 ? 4 :
          first >= 0xe0 && first <= 0xef ? 3 : first >= 0xc2 && first <= 0xdf ? 2 : 0;
      uint32_t code = first & (0x7f >> length);
      int consumed = 1;
      for (; consumed < length && i < bytes.size(); ++consumed) {
        const auto next = byte(i);
        if ((next & 0xc0) != 0x80 ||
            (consumed == 1 && ((first == 0xe0 && next < 0xa0) ||
                (first == 0xf0 && next < 0x90) || (first == 0xf4 && next >= 0x90)))) break;
        code = (code << 6) | (next & 0x3f);
        ++i;
      }
      if (consumed != length || (code >= 0xd800 && code <= 0xdfff)) text += u'\ufffd';
      else text += CodePoint(code);
    }
    return text;
  }
  if (encoding == Encoding::Utf32 || encoding == Encoding::Utf32Le || encoding == Encoding::Utf32Be) {
    const auto scalar = [&](size_t at, bool little) {
      uint32_t value = 0;
      for (unsigned octet = 0; octet < 4; ++octet)
        value = (value << 8) | byte(at + (little ? 3 - octet : octet));
      return value;
    };
    bool little = encoding == Encoding::Utf32Le;
    size_t i = 0;
    if (bytes.size() >= 4) {
      if (encoding != Encoding::Utf32Le && scalar(0, false) == 0xfeff) i = 4;
      else if (encoding != Encoding::Utf32Be && scalar(0, true) == 0xfeff) {
        little = true;
        i = 4;
      }
    }
    for (; bytes.size() - i >= 4; i += 4) {
      const auto cp = scalar(i, little);
      if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) text += u'\ufffd';
      else text += CodePoint(cp);
    }
    if (i < bytes.size()) text += u'\ufffd';
    return text;
  }
  bool little = encoding == Encoding::Utf16Le;
  size_t i = 0;
  if (encoding == Encoding::Utf16 && bytes.size() >= 2) {
    little = byte(0) == 0xff && byte(1) == 0xfe;
    if (little || (byte(0) == 0xfe && byte(1) == 0xff)) i = 2;
  }
  const auto unit = [&](size_t index) {
    return static_cast<char16_t>((byte(index + little) << 8) | byte(index + !little));
  };
  for (; i + 1 < bytes.size(); i += 2) {
    const auto value = unit(i);
    if (value >= 0xd800 && value <= 0xdbff && i + 3 < bytes.size()) {
      const auto low = unit(i + 2);
      if (low >= 0xdc00 && low <= 0xdfff) {
        text += value;
        text += low;
        i += 2;
        continue;
      }
    }
    text += value >= 0xd800 && value <= 0xdfff ? u'\ufffd' : value;
  }
  if (i < bytes.size()) text += u'\ufffd';
  return text;
}

uint32_t MapCase(uint32_t cp, bool upper) {
  if (cp < 128) {
    if (upper && cp >= 'a' && cp <= 'z') return cp - ('a' - 'A');
    if (!upper && cp >= 'A' && cp <= 'Z') return cp + ('a' - 'A');
    return cp;
  }
  const auto ranges = upper ? std::span<const unicode::CaseRange>(unicode::kUpper)
                            : std::span<const unicode::CaseRange>(unicode::kLower);
  const auto range = std::ranges::lower_bound(ranges, cp, {}, &unicode::CaseRange::last);
  return range != ranges.end() && cp >= range->first && (cp - range->first) % range->step == 0
      ? static_cast<uint32_t>(static_cast<int32_t>(cp) + range->delta) : cp;
}

uint32_t FoldCase(uint32_t cp) { return MapCase(MapCase(cp, true), false); }

int CompareText(std::u16string_view left, std::u16string_view right, bool ignore_case) {
  if (!ignore_case) {
    const auto mismatch = std::ranges::mismatch(left, right);
    if (mismatch.in1 != left.end() && mismatch.in2 != right.end()) return *mismatch.in1 - *mismatch.in2;
  } else {
    for (size_t i = 0, j = 0; i < left.size() && j < right.size();) {
      const uint32_t lhs = ReadCodePoint(left, i);
      const uint32_t rhs = ReadCodePoint(right, j);
      if (lhs != rhs) {
        const int order = static_cast<int>(FoldCase(lhs)) - static_cast<int>(FoldCase(rhs));
        if (order) return order;
      }
    }
  }
  return static_cast<int32_t>(left.size()) - static_cast<int32_t>(right.size());
}

std::u16string ChangeCase(std::u16string_view text, bool upper) {
  std::u16string result;
  result.reserve(text.size());
  const auto expansions = upper ? std::span<const unicode::Expansion>(unicode::kUpperExpansions)
                                : std::span<const unicode::Expansion>(unicode::kLowerExpansions);
  const auto cased = [](uint32_t cp) { return MapCase(cp, true) != MapCase(cp, false); };
  const auto ignorable = [](uint32_t cp) {
    return cp == '\'' || cp == 0x2019 || (cp >= 0x0300 && cp <= 0x036f);
  };
  bool preceding_cased = false;
  for (size_t i = 0; i < text.size();) {
    const uint32_t cp = ReadCodePoint(text, i);
    if (cp < 128) {
      result += static_cast<char16_t>(MapCase(cp, upper));
    } else if (const auto expansion = std::ranges::lower_bound(expansions, cp, {}, &unicode::Expansion::source);
               expansion != expansions.end() && expansion->source == cp) {
      for (uint32_t value : expansion->replacement) {
        if (value) result += CodePoint(value);
      }
    } else if (!upper && cp == 0x03a3 && preceding_cased) {
      size_t next = i;
      uint32_t following = 0;
      while (next < text.size()) {
        following = ReadCodePoint(text, next);
        if (!ignorable(following)) break;
      }
      result += cased(following) ? u'σ' : u'ς';
    } else {
      result += CodePoint(MapCase(cp, upper));
    }
    if (!ignorable(cp)) preceding_cased = cased(cp);
  }
  return result;
}

std::u16string CharSlice(Runtime& vm, const Object& chars, int32_t offset, int32_t count) {
  if (offset < 0 || count < 0 || static_cast<uint64_t>(offset) + count > vm.ArrayLength(chars)) {
    vm.Fail("Ljava/lang/StringIndexOutOfBoundsException;");
  }
  if (chars.type->descriptor == "[C") {
    std::u16string result(count, u'\0');
    vm.ReadPrimitiveArray(chars, offset * sizeof(char16_t),
                          {reinterpret_cast<uint8_t*>(result.data()), result.size() * sizeof(char16_t)});
    return result;
  }
  std::u16string result;
  result.reserve(count);
  for (int32_t i = 0; i < count; ++i) result += static_cast<char16_t>(vm.ArrayElement(chars, offset + i).i());
  return result;
}

std::u16string SequenceText(Runtime& vm, Object* object) {
  if (!object) return u"null";
  const std::string_view type = object->type->descriptor;
  if (type == kString || type == "Ljava/lang/StringBuilder;" || type == "Ljava/lang/StringBuffer;") {
    return object->text;
  }
  const int32_t length = CallVirtual(vm, object, "length", "()I").i();
  std::u16string result;
  for (int32_t i = 0; i < length; ++i) {
    result += static_cast<char16_t>(CallVirtual(vm, object, "charAt", "(I)C", std::array{Value::Int(i)}).i());
  }
  return result;
}

std::u16string PrimitiveText(char type, Value value) {
  switch (type) {
    case 'C': return {static_cast<char16_t>(value.i())};
    case 'Z': return value.i() ? u"true" : u"false";
    case 'J': return DecodeUtf8(NumberText(value.j()));
    case 'F': return DecodeUtf8(NumberText(value.f()));
    case 'D': return DecodeUtf8(NumberText(value.d()));
    default: return DecodeUtf8(NumberText(value.i()));
  }
}

struct RegexProgram {
  struct LookBehind {
    std::wregex expression;
    bool negative;
  };
  std::wregex expression;
  std::map<std::u16string, int32_t> named_groups;
  std::optional<LookBehind> look_behind;
  bool marks = false;
  bool end_anchor = false;

  size_t LookBehindGroups() const {
    return look_behind ? look_behind->expression.mark_count() : 0;
  }

  size_t GroupCount() const { return expression.mark_count() + LookBehindGroups(); }
};

std::wstring_view RegexProperty(std::u16string_view name, bool unicode_classes) {
  if (name == u"Zs") return L" \u00a0\u1680\u2000-\u200a\u202f\u205f\u3000";
  if (name == u"javaWhitespace") return L"\t-\r\u001c-\u001f \u1680\u2000-\u2006"
      L"\u2008-\u200a\u2028\u2029\u205f\u3000";
  if (unicode_classes) return {};
  constexpr std::pair<std::u16string_view, std::wstring_view> posix[]{
      {u"Lower", L"a-z"}, {u"Upper", L"A-Z"}, {u"ASCII", L"\\x00-\\x7f"},
      {u"Alpha", L"a-zA-Z"}, {u"Digit", L"0-9"}, {u"Alnum", L"a-zA-Z0-9"},
      {u"Punct", L"\\x21-\\x2f\\x3a-\\x40\\x5b-\\x60\\x7b-\\x7e"},
      {u"Graph", L"\\x21-\\x7e"}, {u"Print", L"\\x20-\\x7e"},
      {u"Blank", L" \t"}, {u"Cntrl", L"\\x00-\\x1f\\x7f"},
      {u"XDigit", L"0-9a-fA-F"}, {u"Space", L" \t-\r"}};
  for (const auto& [property, ranges] : posix) {
    if (property == name) return ranges;
  }
  return {};
}

// Translate Java's nested character sets to ECMAScript unions and lookaheads.
std::u16string TranslateRegexClass(std::u16string_view pattern, size_t& cursor, unsigned depth) {
  if (depth == 64) throw std::regex_error(std::regex_constants::error_complexity);
  const bool negate = cursor < pattern.size() && pattern[cursor] == u'^';
  cursor += negate;
  bool nested = false, started = false;
  std::u16string run, alternatives, intersections;
  size_t arms = 0;
  const auto add = [&](std::u16string_view arm) {
    if (arms++) alternatives += u'|';
    alternatives += arm;
  };
  const auto flush = [&] {
    if (run.empty()) return;
    add(u"[" + run + u"]");
    run.clear();
  };
  const auto finish_union = [&] {
    flush();
    if (!arms) throw std::regex_error(std::regex_constants::error_brack);
    if (std::exchange(arms, 0) > 1) return u"(?:" + std::exchange(alternatives, {}) + u")";
    return std::exchange(alternatives, {});
  };
  while (cursor < pattern.size()) {
    const auto ch = pattern[cursor++];
    if (ch == u']' && started) {
      auto last = finish_union();
      if (!intersections.empty()) last = u"(?:" + intersections + last + u")";
      if (!negate) return last;
      if (!nested && intersections.empty()) {
        last.insert(1, 1, u'^');
        return last;
      }
      return u"(?:(?!" + last + u")[\\s\\S])";
    }
    if (ch == u'[') {
      flush();
      add(TranslateRegexClass(pattern, cursor, depth + 1));
      nested = true;
    } else if (ch == u'&' && cursor < pattern.size() && pattern[cursor] == u'&') {
      ++cursor;
      intersections += u"(?=" + finish_union() + u")";
    } else {
      if (ch == u']') run += u'\\';
      run += ch;
      if (ch == u'\\' && cursor < pattern.size()) {
        const auto escaped = pattern[cursor++];
        run += escaped;
        if (escaped == u'Q') {
          const auto end = pattern.find(u"\\E", cursor);
          if (end == pattern.npos) break;
          run += pattern.substr(cursor, end + 2 - cursor);
          cursor = end + 2;
        }
      }
    }
    started = true;
  }
  throw std::regex_error(std::regex_constants::error_brack);
}

std::u16string TranslateRegexClasses(std::u16string_view pattern, bool comments) {
  std::u16string result;
  for (size_t i = 0; i < pattern.size();) {
    const auto ch = pattern[i++];
    if (ch == u'[') {
      result += TranslateRegexClass(pattern, i, 0);
      continue;
    }
    result += ch;
    if (ch == u'\\' && i < pattern.size()) {
      const auto escaped = pattern[i++];
      result += escaped;
      if (escaped != u'Q') continue;
      const auto end = pattern.find(u"\\E", i);
      const size_t after = end == pattern.npos ? pattern.size() : end + 2;
      result += pattern.substr(i, after - i);
      i = after;
    } else if (comments && ch == u'#') {
      const auto end = pattern.find_first_of(u"\r\n", i);
      const auto after = end == pattern.npos ? pattern.size() : end;
      result += pattern.substr(i, after - i);
      i = after;
    }
  }
  return result;
}

size_t FindRegexBoundary(std::u16string_view pattern, char16_t boundary, bool comments) {
  int depth = 0;
  bool in_class = false;
  for (size_t i = 0; i < pattern.size(); ++i) {
    const auto ch = pattern[i];
    if (ch == u'\\') {
      if (++i < pattern.size() && pattern[i] == u'Q') {
        const auto end = pattern.find(u"\\E", i + 1);
        if (end == pattern.npos) break;
        i = end + 1;
      }
    } else if (in_class) {
      if (ch == u']') in_class = false;
    } else if (ch == u'[') {
      in_class = true;
    } else if (comments && ch == u'#') {
      i = pattern.find_first_of(u"\r\n", i + 1);
      if (i == pattern.npos) break;
    } else {
      if (depth == 0 && ch == boundary) return i;
      if (ch == u'(') ++depth;
      if (ch == u')') --depth;
    }
  }
  return pattern.npos;
}

void AppendOtherAsciiCase(std::wstring& result, wchar_t first, wchar_t last) {
  constexpr int difference = L'a' - L'A';
  constexpr std::pair<wchar_t, int> ranges[]{{L'A', difference}, {L'a', -difference}};
  for (const auto [base, shift] : ranges) {
    const auto begin = std::max(first, base);
    const auto end = std::min(last, static_cast<wchar_t>(base + 25));
    if (begin > end) continue;
    result += static_cast<wchar_t>(begin + shift);
    if (begin != end) {
      result += L'-';
      result += static_cast<wchar_t>(end + shift);
    }
  }
}

wchar_t ReadRegexCaseLiteral(std::wstring_view pattern, size_t& i) {
  const auto ch = pattern[i++];
  if (ch != L'\\' || i == pattern.size()) return ch;
  const auto escaped = pattern[i++];
  const size_t digits = escaped == L'x' ? 2 : escaped == L'u' ? 4 : 0;
  if (!digits || i + digits > pattern.size()) return 0;
  unsigned value = 0;
  for (const auto digit : pattern.substr(i, digits)) {
    const auto hex = std::wstring_view(L"0123456789abcdef").find(
        digit >= L'A' && digit <= L'F' ? digit + (L'a' - L'A') : digit);
    if (hex == std::wstring_view::npos) return 0;
    value = value * 16 + hex;
  }
  i += digits;
  return static_cast<wchar_t>(value);
}

// ECMAScript has global case folding only. Preserve scoped Java ASCII folding
// by expanding letters and ranges in each case-insensitive part of the pattern.
std::wstring ExpandScopedRegexCase(std::wstring_view pattern, bool fold) {
  std::wstring result;
  std::vector<bool> scopes;
  for (size_t i = 0; i < pattern.size();) {
    const auto ch = pattern[i++];
    if (ch == L'(') {
      scopes.push_back(fold);
      const auto suffix = pattern.substr(i);
      if (suffix.starts_with(L"?i:") || suffix.starts_with(L"?-i:")) {
        fold = suffix[1] == L'i';
        i += fold ? 3 : 4;
        result += L"(?:";
      } else {
        result += ch;
      }
    } else if (ch == L')') {
      if (!scopes.empty()) {
        fold = scopes.back();
        scopes.pop_back();
      }
      result += ch;
    } else if (ch == L'[') {
      const size_t start = i;
      if (i < pattern.size() && pattern[i] == L'^') ++i;
      std::wstring additions;
      bool trailing_dash = false;
      while (i < pattern.size() && pattern[i] != L']') {
        trailing_dash = pattern[i] == L'-';
        const auto first = ReadRegexCaseLiteral(pattern, i);
        if (fold && first && i + 1 < pattern.size() && pattern[i] == L'-' && pattern[i + 1] != L']') {
          size_t end = i + 1;
          if (const auto last = ReadRegexCaseLiteral(pattern, end)) {
            AppendOtherAsciiCase(additions, first, last);
            i = end;
            trailing_dash = false;
            continue;
          }
        }
        if (fold) AppendOtherAsciiCase(additions, first, first);
      }
      result += ch;
      // Put the expansion before the original closing bracket while keeping a literal trailing dash.
      trailing_dash &= !additions.empty();
      result += pattern.substr(start, i - start - trailing_dash);
      result += additions;
      if (trailing_dash) result += L'-';
      if (i < pattern.size()) result += pattern[i++];
    } else {
      const auto start = i - 1;
      i = start;
      const auto literal = ReadRegexCaseLiteral(pattern, i);
      if (fold && ((literal >= L'A' && literal <= L'Z') || (literal >= L'a' && literal <= L'z'))) {
        result += L'[';
        result += pattern.substr(start, i - start);
        AppendOtherAsciiCase(result, literal, literal);
        result += L']';
      } else {
        result += pattern.substr(start, i - start);
      }
    }
  }
  return result;
}

void CombineRegexSurrogates(std::wstring& text) {
  if constexpr (sizeof(wchar_t) >= 4) {
    size_t write = 0;
    for (size_t read = 0; read < text.size();) {
      const auto first = text[read++];
      if (first >= 0xd800 && first <= 0xdbff && read < text.size() &&
          text[read] >= 0xdc00 && text[read] <= 0xdfff) {
        text[write++] = static_cast<wchar_t>(0x10000 + ((first - 0xd800) << 10) + text[read++] - 0xdc00);
      } else {
        text[write++] = first;
      }
    }
    text.resize(write);
  }
}

std::wregex CompileRegex(Runtime& vm, std::u16string_view pattern, int flags = 0,
                         RegexProgram* program = nullptr) {
  constexpr int kCaseInsensitive = 2, kComments = 4, kMultiline = 8, kLiteral = 16;
  constexpr int kDotAll = 32, kUnicodeClasses = 256;
  std::wstring translated;
  bool in_class = false;
  bool quoted = (flags & kLiteral) != 0;
  int32_t group_count = 0;
  const auto original = pattern;
  const auto invalid = [&] { vm.Fail("Ljava/util/regex/PatternSyntaxException;", EncodeUtf8(original)); };
  std::u16string classes;
  std::map<std::u16string, int32_t> look_behind_names;
  if (!quoted) {
    while (pattern.starts_with(u"(?")) {
      const auto end = pattern.find(u')', 2);
      if (end == pattern.npos || end == 2) break;
      const auto options = pattern.substr(2, end - 2);
      if (options.find_first_not_of(u"imsxU") != options.npos) break;
      constexpr std::array bits{kCaseInsensitive, kMultiline, kDotAll, kComments, kUnicodeClasses};
      for (char16_t option : options) flags |= bits[std::u16string_view(u"imsxU").find(option)];
      pattern.remove_prefix(end + 1);
    }
    if (pattern.contains(u'[')) {
      try {
        classes = TranslateRegexClasses(pattern, flags & kComments);
      } catch (const std::regex_error&) {
        invalid();
      }
      pattern = classes;
    }
    if (program && (pattern.starts_with(u"(?<=") || pattern.starts_with(u"(?<!"))) {
      const bool negative = pattern[3] == u'!';
      const auto assertion = pattern.substr(4);
      const auto close = FindRegexBoundary(assertion, u')', flags & kComments);
      if (close == assertion.npos) invalid();
      pattern = assertion.substr(close + 1);
      if (FindRegexBoundary(pattern, u'|', flags & kComments) != pattern.npos) invalid();
      // libc++ implements lookahead. Match a separate assertion against the
      // prefix ending at the consuming expression's start.
      RegexProgram prefix;
      const auto context = u"(?:" + std::u16string(assertion.substr(0, close)) + u")(?![\\s\\S])";
      program->look_behind = RegexProgram::LookBehind{CompileRegex(vm, context, flags, &prefix), negative};
      look_behind_names = std::move(prefix.named_groups);
    }
  }
  for (size_t i = 0; i < pattern.size(); ++i) {
    const char16_t ch = pattern[i];
    if (quoted) {
      if (!(flags & kLiteral) && pattern.substr(i).starts_with(u"\\E")) {
        quoted = false;
        ++i;
        continue;
      }
      if (std::u16string_view(u".\\+*?[]^$(){}|").contains(ch) || (in_class && ch == u'-')) translated += L'\\';
      translated += ch;
      continue;
    }
    if (ch == u'\\' && i + 1 < pattern.size()) {
      const char16_t escaped = pattern[++i];
      if (escaped == u'Q') {
        quoted = true;
      } else if (!in_class && escaped == u'A' && !(flags & kMultiline)) {
        translated += L'^';
      } else if (!in_class && escaped == u'z') {
        translated += L"$(?![\\s\\S])";
        if (program) program->end_anchor = true;
      } else if ((escaped == u'p' || (escaped == u'P' && !in_class)) &&
                 pattern.substr(i + 1).starts_with(u"{")) {
        const auto end = pattern.find(u'}', i + 2);
        if (end == pattern.npos) invalid();
        const auto property = RegexProperty(pattern.substr(i + 2, end - i - 2), flags & kUnicodeClasses);
        if (property.empty()) invalid();
        if (!in_class) translated += escaped == u'P' ? L"[^" : L"[";
        translated += property;
        if (!in_class) translated += L']';
        i = end;
      } else if (escaped == u'h' || (escaped == u's' && (flags & kUnicodeClasses))) {
        if (!in_class) translated += L'[';
        translated += escaped == u'h' ? L" \t\u00a0\u1680\u180e\u2000-\u200a\u202f\u205f\u3000"
            : L" \t-\r\u0085\u00a0\u1680\u2000-\u200a\u2028\u2029\u202f\u205f\u3000";
        if (!in_class) translated += L']';
      } else if (escaped == u'k' && program && pattern.substr(i + 1).starts_with(u"<")) {
        const auto end = pattern.find(u'>', i + 2);
        if (end == pattern.npos) invalid();
        const auto name = program->named_groups.find(std::u16string(pattern.substr(i + 2, end - i - 2)));
        if (name == program->named_groups.end()) invalid();
        translated += L"(?:\\" + std::to_wstring(name->second) + L")";
        i = end;
      } else {
        if (!in_class && escaped >= u'1' && escaped <= u'9' && program && program->LookBehindGroups()) {
          invalid();
        }
        // Java permits escaping punctuation that has no special meaning in ECMAScript.
        const bool alphanumeric = (escaped >= u'a' && escaped <= u'z') ||
            (escaped >= u'A' && escaped <= u'Z') || (escaped >= u'0' && escaped <= u'9');
        const std::u16string_view special = in_class ? u"\\[]^-" : u"\\.[]{}()+*?|^$";
        if (alphanumeric || special.contains(escaped)) translated += L'\\';
        translated += escaped;
      }
      continue;
    }
    if (!in_class && (flags & kComments)) {
      if (std::u16string_view(u" \t\r\n\f\v").contains(ch)) continue;
      if (ch == u'#') {
        const auto line = pattern.find_first_of(u"\r\n", i + 1);
        if (line == pattern.npos) break;
        i = line;
        continue;
      }
    }
    if (!in_class && ch == u'(' && program) {
      const auto suffix = pattern.substr(i + 1);
      if (!suffix.starts_with(u"?")) ++group_count;
      if (suffix.starts_with(u"?<") && !suffix.starts_with(u"?<=") && !suffix.starts_with(u"?<!")) {
        const auto end = pattern.find(u'>', i + 3);
        if (end == pattern.npos || end == i + 3 ||
            !program->named_groups.emplace(pattern.substr(i + 3, end - i - 3), ++group_count).second) invalid();
        i = end;
      }
    }
    if (!in_class && ch == u'.' && (flags & kDotAll)) {
      translated += L"[\\s\\S]";
      continue;
    }
    if (!in_class && ch == u'$' && program) program->end_anchor = true;
    if (ch == u'[') in_class = true;
    if (ch == u']') in_class = false;
    translated += ch;
  }
  if (program && program->look_behind) {
    const auto offset = static_cast<int32_t>(program->LookBehindGroups());
    for (auto& [name, index] : program->named_groups) index += offset;
    for (auto& [name, index] : look_behind_names) {
      if (!program->named_groups.emplace(name, index).second) invalid();
    }
  }
  try {
    auto opt = std::regex_constants::ECMAScript;
    if (!(flags & kLiteral) && (translated.contains(L"(?i:") || translated.contains(L"(?-i:"))) {
      translated = ExpandScopedRegexCase(translated, flags & kCaseInsensitive);
    } else if (flags & kCaseInsensitive) {
      opt |= std::regex_constants::icase;
    }
    CombineRegexSurrogates(translated);
    if (flags & kMultiline) opt |= std::regex_constants::multiline;
    return std::wregex(translated, opt);
  } catch (const std::regex_error&) {
    vm.Fail("Ljava/util/regex/PatternSyntaxException;", EncodeUtf8(original));
  }
}

const RegexProgram& GetRegex(Runtime& vm, const Object* pattern) {
  const auto program = vm.regex_programs.find(pattern);
  if (program == vm.regex_programs.end()) vm.Fail("Ljava/lang/IllegalStateException;", "Regex has not been compiled");
  return *static_cast<const RegexProgram*>(program->second.get());
}

std::pair<size_t, size_t> MatchMarks(Runtime& vm, std::u16string_view text, size_t start,
                                     size_t end, bool find) {
  auto& type = vm.linker.FindMethod(vm.linker.Resolve("Ljava/text/Normalizer;"), "characterType", "(I)I", true);
  const auto mark_at = [&](size_t& at) {
    const auto point = ReadCodePoint(text.substr(0, end), at);
    const auto kind = vm.Invoke(type, nullptr, std::array{Value::Int(static_cast<int32_t>(point))}).i();
    return kind >= 6 && kind <= 8;
  };
  for (size_t offset = start; offset < end;) {
    const size_t begin = offset;
    if (mark_at(offset)) {
      while (offset < end) {
        size_t next = offset;
        if (!mark_at(next)) break;
        offset = next;
      }
      return {begin, offset};
    }
    if (!find) break;
  }
  return {end, end};
}

Value MatchRegex(Runtime& vm, Object* self, Values a) {
  const auto& program = GetRegex(vm, self);
  const auto& text = vm.NonNull(a[0].ref()).text;
  const int32_t from = a[1].i(), to = a[2].i(), start = a[3].i(), mode = a[4].i() & 3;
  if (from < 0 || to < from || start < from || static_cast<size_t>(to) > text.size()) {
    vm.Fail("Ljava/lang/IndexOutOfBoundsException;", "Regex region is outside the string");
  }
  if (start > to) return Value::Int(2);
  auto& groups = vm.NonNull(a[5].ref());
  if (groups.ArrayLength() < 2 * (1 + program.GroupCount())) {
    vm.Fail("Ljava/lang/IndexOutOfBoundsException;", "Regex capture array is too small");
  }
  if (program.marks) {
    const auto [begin, end] = MatchMarks(vm, text, start, to, mode == 0);
    if (begin == end || (mode == 2 && end != static_cast<size_t>(to))) return Value::Int(2);
    vm.StoreArrayElement(groups, 0, Value::Int(begin));
    vm.StoreArrayElement(groups, 1, Value::Int(end));
    return Value::Int(end == static_cast<size_t>(to) ? 3 : 1);
  }
  const bool anchors = (a[4].i() & 4) != 0;
  const bool transparent = (a[4].i() & 8) != 0;
  std::wstring wide;
  std::vector<int32_t> utf16_offsets;
  size_t wide_from = from, wide_start = start, wide_to = to;
  if (sizeof(wchar_t) >= 4 && std::ranges::any_of(text, [](char16_t ch) { return ch >= 0xd800 && ch <= 0xdbff; })) {
    wide.reserve(text.size());
    utf16_offsets.reserve(text.size() + 1);
    // Region bounds and explicit find offsets can split a surrogate pair.
    const auto append = [&](size_t first, size_t last) {
      const auto prefix = std::u16string_view(text).substr(0, last);
      while (first < last) {
        utf16_offsets.push_back(first);
        wide += static_cast<wchar_t>(ReadCodePoint(prefix, first));
      }
      return wide.size();
    };
    wide_from = append(0, from);
    wide_start = append(from, start);
    wide_to = append(start, to);
    append(to, text.size());
    utf16_offsets.push_back(text.size());
  } else {
    wide.assign(text.begin(), text.end());
  }
  const auto offset = [&](std::wstring::const_iterator point) {
    const auto index = static_cast<int32_t>(point - wide.cbegin());
    return utf16_offsets.empty() ? index : utf16_offsets[index];
  };
  const auto save = [&](size_t group, const std::wssub_match& capture) {
    vm.StoreArrayElement(groups, group * 2, Value::Int(capture.matched ? offset(capture.first) : -1));
    vm.StoreArrayElement(groups, group * 2 + 1, Value::Int(capture.matched ? offset(capture.second) : -1));
  };
  try {
    const auto end = wide.cbegin() + wide_to;
    auto begin = wide.cbegin() + wide_start;
    for (;;) {
      auto flags = std::regex_constants::match_default;
      if (begin > wide.cbegin() + wide_from || ((!anchors || transparent) && begin > wide.cbegin())) {
        flags |= std::regex_constants::match_prev_avail;
      }
      if (!anchors && static_cast<size_t>(to) < text.size()) flags |= std::regex_constants::match_not_eol;
      if (mode == 1) flags |= std::regex_constants::match_continuous;
      std::wsmatch match;
      const bool found = mode == 2 ? std::regex_match(begin, end, match, program.expression, flags)
                                   : std::regex_search(begin, end, match, program.expression, flags);
      if (!found) return Value::Int(2);
      if (const auto& look_behind = program.look_behind) {
        const auto lower = transparent ? 0 : wide_from;
        auto prefix_flags = std::regex_constants::match_default;
        if (!anchors && lower > 0) prefix_flags |= std::regex_constants::match_prev_avail;
        if (match[0].first < wide.cbegin() + (anchors ? wide_to : wide.size())) {
          prefix_flags |= std::regex_constants::match_not_eol;
        }
        std::wsmatch prefix;
        const bool preceded = std::regex_search(wide.cbegin() + lower, match[0].first,
                                               prefix, look_behind->expression, prefix_flags);
        if (preceded == look_behind->negative) {
          if (mode != 0 || match[0].first == end) return Value::Int(2);
          begin = match[0].first + 1;
          continue;
        }
        for (size_t i = 1; i <= program.LookBehindGroups(); ++i) {
          save(i, preceded ? prefix[i] : std::wssub_match{});
        }
      }
      save(0, match[0]);
      for (size_t i = 1; i < match.size(); ++i) save(program.LookBehindGroups() + i, match[i]);
      break;
    }
  } catch (const std::regex_error& error) {
    vm.Fail("Ljava/lang/StackOverflowError;", error.what());
  }
  return Value::Int(vm.ArrayElement(groups, 1).i() == to ? 3 | (program.end_anchor ? 4 : 0) : 1);
}

void InstallRegex(Runtime& vm) {
  constexpr auto owner = "Ljava/util/regex/Pattern;";
  auto& cl = vm.linker;
  cl.AddBootNative(owner, "compileNative", "(Ljava/lang/String;I)V", [](Runtime& vm, Object* self, Values a) {
    const auto& text = vm.NonNull(a[0].ref()).text;
    auto program = std::make_shared<RegexProgram>();
    program->marks = text == u"\\p{M}+" && !(a[1].i() & 16);
    if (!program->marks) program->expression = CompileRegex(vm, text, a[1].i(), program.get());
    vm.regex_programs.insert_or_assign(self, std::move(program));
    self->has_native_resources = true;
    return Value{};
  });
  cl.AddBootNative(owner, "groupCountNative", "()I", [](Runtime& vm, Object* self, Values) {
    return Value::Int(static_cast<int32_t>(GetRegex(vm, self).GroupCount()));
  });
  cl.AddBootNative(owner, "namedGroupNative", "(Ljava/lang/String;)I", [](Runtime& vm, Object* self, Values a) {
    const auto& named = GetRegex(vm, self).named_groups;
    const auto match = named.find(vm.NonNull(a[0].ref()).text);
    return Value::Int(match == named.end() ? -1 : match->second);
  });
  cl.AddBootNative(owner, "matchNative", "(Ljava/lang/String;IIII[I)I", MatchRegex);
}

void CompressMd5(std::span<int32_t> state, std::span<const uint32_t, 16> words) {
  constexpr std::array<uint32_t, 64> constants{
      0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
      0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
      0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
      0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
      0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
      0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
      0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
      0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
  constexpr std::array shifts{7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};
  std::array<uint32_t, 4> hash{};
  std::ranges::copy(state, hash.begin());
  auto [a, b, c, d] = hash;
  for (size_t i = 0; i < constants.size(); ++i) {
    uint32_t mix;
    size_t word;
    if (i < 16) {
      mix = (b & c) | (~b & d);
      word = i;
    } else if (i < 32) {
      mix = (d & b) | (~d & c);
      word = (5 * i + 1) & 15;
    } else if (i < 48) {
      mix = b ^ c ^ d;
      word = (3 * i + 5) & 15;
    } else {
      mix = c ^ (b | ~d);
      word = (7 * i) & 15;
    }
    const uint32_t next = b + std::rotl(a + mix + constants[i] + words[word], shifts[(i / 16) * 4 + i % 4]);
    a = d;
    d = c;
    c = b;
    b = next;
  }
  const std::array compressed{a, b, c, d};
  for (size_t i = 0; i < hash.size(); ++i)
    state[i] = std::bit_cast<int32_t>(hash[i] + compressed[i]);
}

void CompressSha256(std::span<int32_t> state, std::span<uint32_t, 64> words) {
  constexpr std::array<uint32_t, 64> constants{
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  for (size_t i = 16; i < words.size(); ++i) {
    const auto x = words[i - 15];
    const auto y = words[i - 2];
    words[i] = words[i - 16] + (std::rotr(x, 7) ^ std::rotr(x, 18) ^ (x >> 3)) +
        words[i - 7] + (std::rotr(y, 17) ^ std::rotr(y, 19) ^ (y >> 10));
  }
  std::array<uint32_t, 8> hash{};
  std::ranges::copy(state, hash.begin());
  auto [a, b, c, d, e, f, g, h] = hash;
  for (size_t i = 0; i < words.size(); ++i) {
    const auto choose = (e & f) ^ (~e & g);
    const auto majority = (a & b) ^ (a & c) ^ (b & c);
    const auto first = h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) +
        choose + constants[i] + words[i];
    const auto second = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) + majority;
    h = g;
    g = f;
    f = e;
    e = d + first;
    d = c;
    c = b;
    b = a;
    a = first + second;
  }
  const std::array compressed{a, b, c, d, e, f, g, h};
  for (size_t i = 0; i < hash.size(); ++i)
    state[i] = std::bit_cast<int32_t>(hash[i] + compressed[i]);
}

void InstallMessageDigest(Runtime& vm) {
  const Builtin compress = [](Runtime& vm, Object*, Values a) {
        auto& state_array = vm.NonNull(a[0].ref());
        const auto& input_array = vm.NonNull(a[1].ref());
        const auto states = state_array.ArrayLength();
        const auto offset = static_cast<size_t>(a[2].i());
        if ((states != 4 && states != 5 && states != 8) ||
            offset > input_array.ArrayLength() || input_array.ArrayLength() - offset < 64) {
          vm.Fail("Ljava/lang/IndexOutOfBoundsException;", "Invalid digest block");
        }
        std::array<int32_t, 8> state_buffer;
        auto state = std::span(state_buffer).first(states);
        std::span<uint8_t> state_bytes{reinterpret_cast<uint8_t*>(state.data()), state.size_bytes()};
        vm.ReadPrimitiveArray(state_array, 0, state_bytes);
        std::array<uint8_t, 64> input;
        vm.ReadPrimitiveArray(input_array, offset, input);
        std::array<uint32_t, 80> words{};
        for (size_t i = 0; i < 16; ++i) {
          const size_t at = i * 4;
          for (size_t j = 0; j < 4; ++j) {
            const auto index = state.size() == 4 ? at + 3 - j : at + j;
            words[i] = (words[i] << 8) | input[index];
          }
        }
        if (state.size() == 4) {
          CompressMd5(state, std::span(words).first<16>());
          vm.WritePrimitiveArray(state_array, 0, state_bytes);
          return Value{};
        }
        if (state.size() == 8) {
          CompressSha256(state, std::span(words).first<64>());
          vm.WritePrimitiveArray(state_array, 0, state_bytes);
          return Value{};
        }
        for (size_t i = 16; i < words.size(); ++i) {
          words[i] = std::rotl(words[i - 3] ^ words[i - 8] ^ words[i - 14] ^ words[i - 16], 1);
        }
        std::array<uint32_t, 5> hash{};
        std::ranges::copy(state, hash.begin());
        auto [w0, w1, w2, w3, w4] = hash;
        for (size_t i = 0; i < words.size(); ++i) {
          uint32_t mix, constant;
          if (i < 20) {
            mix = (w1 & w2) | (~w1 & w3);
            constant = 0x5a827999;
          } else if (i < 40) {
            mix = w1 ^ w2 ^ w3;
            constant = 0x6ed9eba1;
          } else if (i < 60) {
            mix = (w1 & w2) | (w1 & w3) | (w2 & w3);
            constant = 0x8f1bbcdc;
          } else {
            mix = w1 ^ w2 ^ w3;
            constant = 0xca62c1d6;
          }
          const uint32_t next = std::rotl(w0, 5) + mix + w4 + constant + words[i];
          w4 = w3;
          w3 = w2;
          w2 = std::rotl(w1, 30);
          w1 = w0;
          w0 = next;
        }
        const std::array compressed{w0, w1, w2, w3, w4};
        for (size_t i = 0; i < hash.size(); ++i) {
          state[i] = std::bit_cast<int32_t>(hash[i] + compressed[i]);
        vm.WritePrimitiveArray(state_array, 0, state_bytes);
        }
        return Value{};
      };
  vm.linker.AddBootNative("Ljava/security/MessageDigest$EmbeddedDigest;", "compress", "([I[BI)V", compress);
  vm.linker.AddBootNative("Ljava/security/MessageDigest$EmbeddedSha1;", "compress", "([I[BI)V", compress);
}

constexpr std::array<uint32_t, 256> kCrc32Table = [] {
  std::array<uint32_t, 256> table{};
  for (uint32_t i = 0; i < table.size(); ++i) {
    uint32_t bits = i;
    for (int bit = 0; bit < 8; ++bit)
      bits = (bits >> 1) ^ ((bits & 1) ? 0xedb88320u : 0);
    table[i] = bits;
  }
  return table;
}();

void InstallChecksum(Runtime& vm) {
  constexpr auto name = "Ljava/util/zip/CRC32;";
  vm.linker.AddBootNative(name, "update", "(II)I", [](Runtime&, Object*, Values a) {
    const uint32_t crc = ~static_cast<uint32_t>(a[0].i());
    const uint32_t next = ~(kCrc32Table[(crc ^ a[1].i()) & 255u] ^ (crc >> 8));
    return Value::Int(std::bit_cast<int32_t>(next));
  });
  vm.linker.AddBootNative(name, "updateBytes0", "(I[BII)I", [](Runtime& vm, Object*, Values a) {
    const auto& array = vm.NonNull(a[1].ref());
    const auto offset = a[2].i(), count = a[3].i();
    if (offset < 0 || count < 0 || static_cast<uint64_t>(offset) + count > vm.ArrayLength(array))
      vm.Fail("Ljava/lang/ArrayIndexOutOfBoundsException;");
    uint32_t crc = ~static_cast<uint32_t>(a[0].i());
    for (int i = 0; i < count; ++i) {
      const auto byte = vm.ArrayElement(array, offset + i).i();
      crc = kCrc32Table[(crc ^ byte) & 255u] ^ (crc >> 8);
    }
    return Value::Int(std::bit_cast<int32_t>(~crc));
  });
}

Value ReplaceRegex(Runtime& vm, Object* self, Values args) {
  const auto& replacement = vm.NonNull(args[1].ref()).text;
  const auto regex = CompileRegex(vm, vm.NonNull(args[0].ref()).text);
  const std::wstring wide(self->text.begin(), self->text.end());
  const auto end = std::wsregex_iterator();
  auto match = std::wsregex_iterator(wide.begin(), wide.end(), regex);
  if (match == end) return Value::Ref(self);
  std::u16string result;
  size_t cursor = 0;
  for (; match != end; ++match) {
    const size_t start = match->position();
    result.append(self->text, cursor, start - cursor);
    cursor = start + match->length();
    for (size_t i = 0; i < replacement.size(); ++i) {
      const auto ch = replacement[i];
      if (ch == u'\\') {
        if (++i == replacement.size()) vm.Fail("Ljava/lang/IllegalArgumentException;", "Missing escaped character");
        result += replacement[i];
      } else if (ch == u'$') {
        if (++i == replacement.size() || replacement[i] < u'0' || replacement[i] > u'9') {
          vm.Fail("Ljava/lang/IllegalArgumentException;", "Invalid regex group reference");
        }
        size_t group = replacement[i] - u'0';
        if (group >= match->size()) vm.Fail("Ljava/lang/IndexOutOfBoundsException;", "Regex group does not exist");
        while (i + 1 < replacement.size() && replacement[i + 1] >= u'0' && replacement[i + 1] <= u'9') {
          const size_t next = group * 10 + (replacement[i + 1] - u'0');
          if (next >= match->size()) break;
          group = next;
          ++i;
        }
        if ((*match)[group].matched) result.append(self->text, match->position(group), match->length(group));
      } else {
        result += ch;
      }
    }
  }
  result.append(self->text, cursor, self->text.size() - cursor);
  return StringValue(vm, std::move(result));
}

Value Split(Runtime& vm, Object* self, Values args) {
  const auto& pattern = vm.NonNull(args[0].ref()).text;
  const int32_t limit = args.size() > 1 ? args[1].i() : 0;
  const std::u16string_view text = self->text;
  std::vector<std::u16string_view> parts;
  size_t cursor = 0;
  const auto add_match = [&](size_t position, size_t width) {
    if (limit > 0 && parts.size() + 1 == static_cast<size_t>(limit)) return false;
    if (position == 0 && width == 0) return true;
    parts.push_back(text.substr(cursor, position - cursor));
    cursor = position + width;
    return true;
  };
  constexpr std::u16string_view meta = u".\\+*?[]^$(){}|";
  if (pattern.empty()) {
    for (size_t i = 1; i <= text.size() && add_match(i, 0); ++i) {}
  } else if (pattern.find_first_of(meta) == pattern.npos ||
             (pattern.size() == 2 && pattern[0] == u'\\' && meta.contains(pattern[1]))) {
    const auto literal = std::u16string_view(pattern).substr(pattern[0] == u'\\');
    for (size_t next = text.find(literal); next != text.npos && add_match(next, literal.size());
         next = text.find(literal, cursor)) {}
  } else {
    const auto regex = CompileRegex(vm, pattern);
    const std::wstring wide(text.begin(), text.end());
    for (auto it = std::wsregex_iterator(wide.begin(), wide.end(), regex); it != std::wsregex_iterator(); ++it) {
      if (!add_match(it->position(), it->length())) break;
    }
  }
  const bool matched = !parts.empty();
  parts.push_back(text.substr(cursor));
  if (matched && limit == 0) {
    while (!parts.empty() && parts.back().empty()) parts.pop_back();
  }
  RootScope roots(vm);
  auto* array = roots.Hold(vm.NewArray(vm.linker.Resolve("[Ljava/lang/String;"), parts.size()));
  for (size_t i = 0; i < parts.size(); ++i)
    array->SetReferenceElement(i, StringValue(vm, std::u16string(parts[i])).ref());
  return Value::Ref(array);
}

char BoxKind(const Object* object) {
  if (!object) return '\0';
  const auto& name = object->type->descriptor;
  if (name == "Ljava/lang/Integer;") return 'I';
  if (name == "Ljava/lang/Long;") return 'J';
  if (name == "Ljava/lang/Float;") return 'F';
  if (name == "Ljava/lang/Double;") return 'D';
  if (name == "Ljava/lang/Short;") return 'S';
  if (name == "Ljava/lang/Byte;") return 'B';
  if (name == "Ljava/lang/Character;") return 'C';
  if (name == "Ljava/lang/Boolean;") return 'Z';
  return '\0';
}

std::string FormatReal(double value, char conversion, int precision, bool alternate) {
  if (std::isnan(value)) return "NaN";
  if (std::isinf(value)) return "Infinity";
  if (precision < 0 && conversion != 'a') precision = 6;
  std::chars_format format = std::chars_format::fixed;
  if (conversion == 'a') format = std::chars_format::hex;
  if (conversion == 'e' || conversion == 'g') format = std::chars_format::scientific;
  if (conversion == 'g') precision = std::max(1, precision) - 1;
  std::string buffer(512 + std::max(0, precision), '\0');
  const auto write = [&](std::chars_format mode, int digits) {
    char* begin = buffer.data();
    const auto converted = digits < 0 ? std::to_chars(begin, begin + buffer.size(), value, mode)
                                     : std::to_chars(begin, begin + buffer.size(), value, mode, digits);
    return std::string(begin, converted.ptr);
  };
  std::string text = write(format, precision);
  if (conversion == 'g') {
    const int exponent = std::atoi(text.c_str() + text.find('e') + 1);
    if (exponent >= -4 && exponent <= precision) {
      text = write(std::chars_format::fixed, precision - exponent);
    }
  }
  if (conversion == 'a') {
    size_t exponent = text.find('p');
    if (text[exponent + 1] == '+') text.erase(exponent + 1, 1);
    if (!text.contains('.')) text.insert(exponent, ".0");
    text.insert(0, "0x");
  } else if (alternate && !text.contains('.')) {
    const auto exponent = text.find('e');
    text.insert(exponent == text.npos ? text.size() : exponent, 1, '.');
  }
  return text;
}

Value Format(Runtime& vm, Object*, Values args) {
  const bool locale = args.size() == 3;
  const auto& format = vm.NonNull(args[locale].ref()).text;
  Object* array = args[locale + 1].ref();
  const auto values = array ? array->ReferenceArray() : std::span<Object* const>{};
  std::u16string result;
  size_t next = 0, previous = 0;
  bool have_previous = false;
  for (size_t i = 0; i < format.size();) {
    if (format[i] != u'%') {
      result += format[i++];
      continue;
    }
    ++i;
    const auto number = [&] {
      int32_t n = 0;
      while (i < format.size() && format[i] >= u'0' && format[i] <= u'9') {
        if (n > (INT32_MAX - (format[i] - u'0')) / 10) vm.Fail("Ljava/util/IllegalFormatException;");
        n = n * 10 + format[i++] - u'0';
      }
      return n;
    };
    const size_t start = i;
    const int32_t index = number();
    const bool explicit_index = i < format.size() && format[i] == u'$';
    if (explicit_index) ++i;
    else i = start;
    const size_t flags_start = i;
    while (i < format.size() && std::u16string_view(u"-#+ 0,(<").contains(format[i])) ++i;
    const auto flags = std::u16string_view(format).substr(flags_start, i - flags_start);
    const int32_t width = number();
    int precision = -1;
    if (i < format.size() && format[i] == u'.') {
      ++i;
      if (i == format.size() || format[i] < u'0' || format[i] > u'9') vm.Fail("Ljava/util/IllegalFormatException;");
      precision = number();
    }
    if (i == format.size()) vm.Fail("Ljava/util/UnknownFormatConversionException;", "%");
    const char16_t raw = format[i++];
    const bool upper = raw >= u'A' && raw <= u'Z';
    const auto conversion = upper ? raw + ('a' - 'A') : raw;
    std::u16string text;
    size_t zero_position = 0;
    bool numeric = false;
    if (conversion == u'%' || conversion == u'n') {
      text += conversion == u'%' ? u'%' : u'\n';
    } else {
      if (flags.contains(u'<')) {
        if (!have_previous) vm.Fail("Ljava/util/MissingFormatArgumentException;");
      } else if (explicit_index) {
        if (!index) vm.Fail("Ljava/util/MissingFormatArgumentException;");
        previous = index - 1;
      } else {
        previous = next++;
      }
      have_previous = true;
      if (array && previous >= values.size()) vm.Fail("Ljava/util/MissingFormatArgumentException;");
      Object* object = array ? values[previous] : nullptr;
      const char kind = BoxKind(object);
      const Value val = object ? object->payload.Get() : Value{};
      if (conversion == u's') {
        text = JavaText(vm, object);
      } else if (conversion == u'b') {
        text = object && (kind != 'Z' || val.i()) ? u"true" : u"false";
      } else if (conversion == u'h') {
        text = object ? DecodeUtf8(Hex(static_cast<uint32_t>(CallVirtual(vm, object, "hashCode", "()I").i()))) : u"null";
      } else if (!std::u16string_view(u"cdoxefga").contains(conversion)) {
        vm.Fail("Ljava/util/UnknownFormatConversionException;", EncodeUtf8(std::u16string(1, raw)));
      } else if (!object) {
        text = u"null";
      } else if (conversion == u'c') {
        if (!std::string_view("CBSI").contains(kind)) vm.Fail("Ljava/util/IllegalFormatConversionException;");
        text = CodePoint(val.i());
        if (text.empty()) vm.Fail("Ljava/util/IllegalFormatCodePointException;");
      } else {
        bool negative = false;
        std::string digits;
        std::u16string prefix;
        if (conversion == u'd' || conversion == u'o' || conversion == u'x') {
          if (!std::string_view("BSIJ").contains(kind)) vm.Fail("Ljava/util/IllegalFormatConversionException;");
          int64_t integer = kind == 'J' ? val.j() : val.i();
          uint64_t bits = integer;
          if (conversion == u'd') {
            negative = integer < 0;
            if (negative) bits = uint64_t{0} - bits;
          } else {
            if (kind == 'B') bits = static_cast<uint8_t>(bits);
            if (kind == 'S') bits = static_cast<uint16_t>(bits);
            if (kind == 'I') bits = static_cast<uint32_t>(bits);
            if (flags.contains(u'#')) prefix = conversion == u'o' ? u"0" : u"0x";
          }
          char buffer[32];
          int radix = conversion == u'd' ? 10 : conversion == u'o' ? 8 : 16;
          const auto converted = std::to_chars(buffer, buffer + sizeof(buffer), bits, radix);
          digits.assign(buffer, converted.ptr);
          numeric = true;
        } else {
          if (kind != 'D' && kind != 'F') vm.Fail("Ljava/util/IllegalFormatConversionException;");
          if (precision > 1000000) vm.Fail("Ljava/lang/OutOfMemoryError;");
          const double real = kind == 'D' ? val.d() : val.f();
          negative = std::signbit(real) && !std::isnan(real);
          numeric = std::isfinite(real);
          digits = FormatReal(std::fabs(real), conversion, precision, flags.contains(u'#'));
        }
        if (flags.contains(u',') && (conversion == u'd' || (conversion == u'f' && numeric))) {
          size_t point = digits.find('.');
          if (point == digits.npos) point = digits.size();
          while (point > 3) { point -= 3; digits.insert(point, 1, ','); }
        }
        const bool parenthesized = negative && flags.contains(u'(');
        if (parenthesized) text += u'(';
        else if (negative) text += u'-';
        else if (digits != "NaN" && flags.contains(u'+')) text += u'+';
        else if (digits != "NaN" && flags.contains(u' ')) text += u' ';
        text += prefix;
        zero_position = text.size() + (conversion == u'a' && numeric ? 2 : 0);
        text += DecodeUtf8(digits);
        if (parenthesized) text += u')';
      }
      if ((conversion == u's' || conversion == u'b' || conversion == u'h') &&
          precision >= 0 && static_cast<size_t>(precision) < text.size()) text.resize(precision);
      if (upper) text = ChangeCase(text, true);
    }
    if (static_cast<size_t>(width) > text.size()) {
      const size_t padding = width - text.size();
      if (flags.contains(u'-')) text.append(padding, u' ');
      else if (numeric && flags.contains(u'0')) text.insert(zero_position, padding, u'0');
      else text.insert(0, padding, u' ');
    }
    result += text;
  }
  return StringValue(vm, std::move(result));
}

void InstallStrings(Runtime& vm) {
  auto& cl = vm.linker;
  auto& str = cl.Define(kString, kObject, art::kAccFinal,
                       {"Ljava/lang/CharSequence;", "Ljava/lang/Comparable;", "Ljava/io/Serializable;"});
  str.builtin_generic_signature = "Ljava/lang/Object;Ljava/lang/CharSequence;"
                                  "Ljava/lang/Comparable<Ljava/lang/String;>;Ljava/io/Serializable;";
  constexpr auto kComparator = "Ljava/util/Comparator;";
  auto& insensitive_order = cl.AddField(str, "CASE_INSENSITIVE_ORDER", kComparator, true);
  insensitive_order.flags |= art::kAccPublic | art::kAccFinal;
  auto& case_comparator = cl.Define("Ljava/lang/String$CaseInsensitiveComparator;", kObject, art::kAccFinal,
                                   {kComparator, "Ljava/io/Serializable;"});
  case_comparator.builtin_generic_signature = "Ljava/lang/Object;Ljava/util/Comparator<Ljava/lang/String;>;"
                                              "Ljava/io/Serializable;";
  auto& serial_version = cl.AddField(case_comparator, "serialVersionUID", "J", true,
                                    Value::Long(8575799808933029326LL));
  serial_version.flags |= art::kAccPrivate | art::kAccFinal;
  cl.AddMethod(str, "<clinit>", "()V", art::kAccStatic,
      [&insensitive_order, &case_comparator](Runtime& vm, Object*, Values) {
        insensitive_order.value = Value::Ref(vm.heap.Allocate(vm, vm.linker.Resolve(case_comparator.descriptor)));
        return Value{};
      });
  const Builtin compare_insensitive = [](Runtime& vm, Object*, Values args) {
    const auto& left = vm.NonNull(args[0].ref());
    const auto& right = vm.NonNull(args[1].ref());
    if (left.type->descriptor != kString || right.type->descriptor != kString) {
      vm.Fail("Ljava/lang/ClassCastException;", "String.CASE_INSENSITIVE_ORDER requires Strings");
    }
    return Value::Int(CompareText(left.text, right.text, true));
  };
  cl.AddMethod(case_comparator, "compare", "(Ljava/lang/String;Ljava/lang/String;)I", 0, compare_insensitive);
  cl.AddMethod(case_comparator, "compare", "(Ljava/lang/Object;Ljava/lang/Object;)I", 0, compare_insensitive);
  cl.AddMethod(case_comparator, "readResolve", "()Ljava/lang/Object;", art::kAccPrivate,
               [&insensitive_order](Runtime&, Object*, Values) { return insensitive_order.value; });
  const auto add = [&](auto name, auto sig, Builtin fn) { cl.AddMethod(str, name, sig, 0, std::move(fn)); };
  add("<init>", "()V", Void);
  add("<init>", "(Ljava/lang/String;)V", [](Runtime& vm, Object* self, Values a) {
    self->SetText(vm.NonNull(a[0].ref()).text);
    return Value{};
  });
  const Builtin from_chars = [](Runtime& vm, Object*, Values a) {
    const auto& chars = vm.NonNull(a[0].ref());
    return StringValue(vm, CharSlice(vm, chars, a.size() == 1 ? 0 : a[1].i(),
                                    a.size() == 1 ? vm.ArrayLength(chars) : a[2].i()));
  };
  for (auto parameters : {"([C)", "([CII)"}) {
    add("<init>", std::string(parameters) + "V", [](Runtime& vm, Object* self, Values a) {
      const auto& chars = vm.NonNull(a[0].ref());
      self->SetText(CharSlice(vm, chars, a.size() == 1 ? 0 : a[1].i(),
                             a.size() == 1 ? vm.ArrayLength(chars) : a[2].i()));
      return Value{};
    });
    const auto string_factory = std::string(parameters) + "Ljava/lang/String;";
    cl.AddMethod(str, "valueOf", string_factory, art::kAccStatic, from_chars);
    cl.AddMethod(str, "copyValueOf", string_factory, art::kAccStatic, from_chars);
  }
  const Builtin from_bytes = [](Runtime& vm, Object* self, Values args) {
    const auto& bytes = vm.NonNull(args[0].ref());
    const auto size = vm.ArrayLength(bytes);
    const bool slice = args.size() >= 3;
    const int32_t start = slice ? args[1].i() : 0;
    const int32_t length = slice ? args[2].i() : size;
    if (start < 0 || length < 0 || uint64_t(start) + length > size) {
      vm.Fail("Ljava/lang/StringIndexOutOfBoundsException;");
    }
    auto encoding = Encoding::Utf8;
    if (args.size() == (slice ? 4 : 2)) {
      const auto& name = vm.NonNull(args.back().ref()).text;
      const auto found = FindEncoding(name);
      if (!found) vm.Fail("Ljava/io/UnsupportedEncodingException;", EncodeUtf8(name));
      encoding = *found;
    }
    if (length == 0) {
      self->SetText({});
    } else if (!bytes.HasArrayData()) {
      std::vector<uint8_t> copy(length);
      vm.ReadPrimitiveArray(bytes, start, copy);
      self->SetText(DecodeString(copy, encoding));
    } else {
      self->SetText(DecodeString(bytes.PrimitiveArrayBytes().subspan(start, length), encoding));
    }
    return Value{};
  };
  for (const auto signature : {"([B)V", "([BII)V", "([BLjava/lang/String;)V",
      "([BIILjava/lang/String;)V", "([BLjava/nio/charset/Charset;)V",
      "([BIILjava/nio/charset/Charset;)V"}) {
    add("<init>", signature, from_bytes);
  }
  const Builtin identity = [](Runtime&, Object* self, Values) { return Value::Ref(self); };
  add("toString", "()Ljava/lang/String;", identity);
  add("intern", "()Ljava/lang/String;", [](Runtime& vm, Object* self, Values) { return Value::Ref(vm.Intern(self)); });
  add("length", "()I", [](Runtime&, Object* self, Values) { return Value::Int(self->text.size()); });
  add("isEmpty", "()Z", [](Runtime&, Object* self, Values) { return Value::Int(self->text.empty()); });
  add("isBlank", "()Z", [](Runtime&, Object* self, Values) {
    return Value::Int(std::ranges::all_of(self->text, IsWhitespace));
  });
  add("strip", "()Ljava/lang/String;", [](Runtime& vm, Object* self, Values) {
    const auto first = std::find_if_not(self->text.begin(), self->text.end(), IsWhitespace);
    const auto last = std::find_if_not(self->text.rbegin(), self->text.rend(), IsWhitespace).base();
    if (first == self->text.begin() && last == self->text.end()) return Value::Ref(self);
    return StringValue(vm, first < last ? std::u16string(first, last) : std::u16string{});
  });
  add("codePointAt", "(I)I", [](Runtime& vm, Object* self, Values a) {
    if (a[0].i() < 0 || static_cast<size_t>(a[0].i()) >= self->text.size())
      vm.Fail("Ljava/lang/StringIndexOutOfBoundsException;");
    size_t offset = a[0].i();
    return Value::Int(ReadCodePoint(self->text, offset));
  });
  add("charAt", "(I)C", [](Runtime& vm, Object* self, Values a) {
    const int32_t i = a[0].i();
    if (i < 0 || static_cast<size_t>(i) >= self->text.size()) vm.Fail("Ljava/lang/StringIndexOutOfBoundsException;");
    return Value::Int(self->text[i]);
  });
  add("equals", "(Ljava/lang/Object;)Z", [](Runtime&, Object* self, Values a) {
    Object* other = a[0].ref();
    return Value::Int(other && self->type == other->type && self->text == other->text);
  });
  add("contentEquals", "(Ljava/lang/CharSequence;)Z", [](Runtime& vm, Object* self, Values a) {
    return Value::Int(self->text == JavaText(vm, &vm.NonNull(a[0].ref())));
  });
  const Builtin compare = [](Runtime& vm, Object* self, Values a) {
    const Object& other = vm.NonNull(a[0].ref());
    if (self->type != other.type) vm.Fail("Ljava/lang/ClassCastException;", other.type->descriptor);
    return Value::Int(CompareText(self->text, other.text, false));
  };
  add("compareTo", "(Ljava/lang/String;)I", compare);
  add("compareTo", "(Ljava/lang/Object;)I", compare);
  add("compareToIgnoreCase", "(Ljava/lang/String;)I", [](Runtime& vm, Object* self, Values a) {
    return Value::Int(CompareText(self->text, vm.NonNull(a[0].ref()).text, true));
  });
  add("equalsIgnoreCase", "(Ljava/lang/String;)Z", [](Runtime&, Object* self, Values a) {
    const auto* other = a[0].ref();
    return Value::Int(other && CompareText(self->text, other->text, true) == 0);
  });
  add("hashCode", "()I", [](Runtime&, Object* self, Values) {
    return Value::Int(self->StringHashCode());
  });
  const Builtin substring = [](Runtime& vm, Object* self, Values a) {
    const auto text = Substring(vm, *self, a[0].i(), a.size() == 1 ? self->text.size() : a[1].i());
    return text.size() == self->text.size() ? Value::Ref(self) : StringValue(vm, std::u16string(text));
  };
  add("substring", "(I)Ljava/lang/String;", substring);
  add("substring", "(II)Ljava/lang/String;", substring);
  add("subSequence", "(II)Ljava/lang/CharSequence;", substring);
  add("concat", "(Ljava/lang/String;)Ljava/lang/String;", [](Runtime& vm, Object* self, Values a) {
    const auto& other = vm.NonNull(a[0].ref()).text;
    return other.empty() ? Value::Ref(self) : StringValue(vm, self->text + other);
  });
  const Builtin starts_with = [](Runtime& vm, Object* self, Values a) {
    const auto& prefix = vm.NonNull(a[0].ref()).text;
    const int32_t offset = a.size() > 1 ? a[1].i() : 0;
    return Value::Int(offset >= 0 && static_cast<size_t>(offset) <= self->text.size() &&
        std::u16string_view(self->text).substr(offset).starts_with(prefix));
  };
  add("startsWith", "(Ljava/lang/String;)Z", starts_with);
  add("startsWith", "(Ljava/lang/String;I)Z", starts_with);
  add("endsWith", "(Ljava/lang/String;)Z", [](Runtime& vm, Object* self, Values a) {
    return Value::Int(self->text.ends_with(vm.NonNull(a[0].ref()).text));
  });
  const Builtin index_of_char = [](Runtime&, Object* self, Values a) {
    const auto needle = CodePoint(a[0].i());
    if (needle.empty()) return Value::Int(-1);
    const size_t pos = self->text.find(needle, a.size() == 1 ? 0 : std::max(0, a[1].i()));
    return Value::Int(pos == std::u16string::npos ? -1 : static_cast<int32_t>(pos));
  };
  add("indexOf", "(I)I", index_of_char);
  add("indexOf", "(II)I", index_of_char);
  const Builtin index_of_string = [](Runtime& vm, Object* self, Values a) {
    const auto& needle = vm.NonNull(a[0].ref()).text;
    const size_t from = a.size() == 1 ? 0 : std::min<size_t>(std::max(0, a[1].i()), self->text.size());
    const size_t pos = self->text.find(needle, from);
    return Value::Int(pos == std::u16string::npos ? -1 : static_cast<int32_t>(pos));
  };
  add("indexOf", "(Ljava/lang/String;)I", index_of_string);
  add("indexOf", "(Ljava/lang/String;I)I", index_of_string);
  const auto last_index = [](bool character) -> Builtin {
    return [character](Runtime& vm, Object* self, Values a) {
      const auto point = character ? CodePoint(a[0].i()) : std::u16string{};
      const std::u16string_view needle = character ? point : vm.NonNull(a[0].ref()).text;
      const int32_t from = a.size() == 1 ? static_cast<int32_t>(self->text.size()) : a[1].i();
      if (from < 0 || (character && needle.empty())) return Value::Int(-1);
      const size_t pos = self->text.rfind(needle, from);
      return Value::Int(pos == self->text.npos ? -1 : static_cast<int32_t>(pos));
    };
  };
  for (auto sig : {"(I)I", "(II)I"}) add("lastIndexOf", sig, last_index(true));
  for (auto sig : {"(Ljava/lang/String;)I", "(Ljava/lang/String;I)I"}) add("lastIndexOf", sig, last_index(false));
  const Builtin region = [](Runtime& vm, Object* self, Values a) {
    const bool flag = a.size() == 5;
    const auto& other = vm.NonNull(a[flag + 1].ref()).text;
    const int64_t left = a[flag].i(), right = a[flag + 2].i(), count = a[flag + 3].i();
    if (left < 0 || right < 0 || left + count > static_cast<int64_t>(self->text.size()) ||
        right + count > static_cast<int64_t>(other.size())) return Value::Int(0);
    if (count <= 0) return Value::Int(1);
    return Value::Int(CompareText(std::u16string_view(self->text).substr(left, count),
        std::u16string_view(other).substr(right, count), flag && a[0].i()) == 0);
  };
  add("regionMatches", "(ILjava/lang/String;II)Z", region);
  add("regionMatches", "(ZILjava/lang/String;II)Z", region);
  add("contains", "(Ljava/lang/CharSequence;)Z", [](Runtime& vm, Object* self, Values a) {
    auto& needle = vm.NonNull(a[0].ref());
    if (needle.type == self->type) return Value::Int(self->text.find(needle.text) != self->text.npos);
    return Value::Int(self->text.find(JavaText(vm, &needle)) != self->text.npos);
  });
  add("trim", "()Ljava/lang/String;", [](Runtime& vm, Object* self, Values) {
    auto text = std::u16string_view(self->text);
    while (!text.empty() && text.front() <= 0x20) text.remove_prefix(1);
    while (!text.empty() && text.back() <= 0x20) text.remove_suffix(1);
    return text.size() == self->text.size() ? Value::Ref(self) : StringValue(vm, std::u16string(text));
  });
  for (bool upper : {false, true}) {
    const Builtin change_case = [upper](Runtime& vm, Object* self, Values a) {
      if (!a.empty()) vm.NonNull(a[0].ref());
      auto text = ChangeCase(self->text, upper);
      return text == self->text ? Value::Ref(self) : StringValue(vm, std::move(text));
    };
    const auto name = upper ? "toUpperCase" : "toLowerCase";
    add(name, "()Ljava/lang/String;", change_case);
    add(name, "(Ljava/util/Locale;)Ljava/lang/String;", change_case);
  }
  add("replace", "(CC)Ljava/lang/String;", [](Runtime& vm, Object* self, Values a) {
    const auto before = static_cast<char16_t>(a[0].i()), after = static_cast<char16_t>(a[1].i());
    if (before == after || !self->text.contains(before)) return Value::Ref(self);
    auto text = self->text;
    std::ranges::replace(text, before, after);
    return text == self->text ? Value::Ref(self) : StringValue(vm, std::move(text));
  });
  add("replace", "(Ljava/lang/CharSequence;Ljava/lang/CharSequence;)Ljava/lang/String;",
      [](Runtime& vm, Object* self, Values a) {
        const auto from = JavaText(vm, &vm.NonNull(a[0].ref()));
        const auto to = JavaText(vm, &vm.NonNull(a[1].ref()));
        std::u16string text;
        size_t cursor = 0;
        if (from.empty()) {
          text = to;
          for (char16_t ch : self->text) { text += ch; text += to; }
        } else {
          for (size_t next; (next = self->text.find(from, cursor)) != text.npos;) {
            text.append(self->text, cursor, next - cursor);
            text += to;
            cursor = next + from.size();
          }
          text.append(self->text, cursor);
        }
        return text == self->text ? Value::Ref(self) : StringValue(vm, std::move(text));
      });
  add("split", "(Ljava/lang/String;)[Ljava/lang/String;", Split);
  add("split", "(Ljava/lang/String;I)[Ljava/lang/String;", Split);
  add("matches", "(Ljava/lang/String;)Z", [](Runtime& vm, Object* self, Values args) {
    auto& pattern = vm.linker.Resolve("Ljava/util/regex/Pattern;");
    auto& matches = vm.linker.FindMethod(pattern, "matches", "(Ljava/lang/String;Ljava/lang/CharSequence;)Z", true);
    return vm.Invoke(matches, nullptr, std::array{args[0], Value::Ref(self)});
  });
  add("replaceFirst", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
      [](Runtime& vm, Object* self, Values args) {
        RootScope roots(vm);
        auto& pattern = vm.linker.Resolve("Ljava/util/regex/Pattern;");
        auto& compile = vm.linker.FindMethod(pattern, "compile", "(Ljava/lang/String;)Ljava/util/regex/Pattern;", true);
        auto* compiled = roots.Hold(vm.Invoke(compile, nullptr, args.first(1))).ref();
        auto* matcher = roots.Hold(CallVirtual(vm, compiled, "matcher",
            "(Ljava/lang/CharSequence;)Ljava/util/regex/Matcher;", std::array{Value::Ref(self)})).ref();
        return CallVirtual(vm, matcher, "replaceFirst", "(Ljava/lang/String;)Ljava/lang/String;", args.subspan(1));
      });
  add("replaceAll", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;", ReplaceRegex);
  add("toCharArray", "()[C", [](Runtime& vm, Object* self, Values) {
    auto* array = vm.NewArray(vm.linker.Resolve("[C"), self->text.size());
    vm.WritePrimitiveArray(*array, 0, {reinterpret_cast<const uint8_t*>(self->text.data()),
                                      self->text.size() * sizeof(char16_t)});
    return Value::Ref(array);
  });
  add("getChars", "(II[CI)V", [](Runtime& vm, Object* self, Values a) {
    const int start = a[0].i();
    const int end = a[1].i();
    if (start < 0 || end < start || static_cast<size_t>(end) > self->text.size()) {
      vm.Fail("Ljava/lang/StringIndexOutOfBoundsException;");
    }
    auto& dest = vm.NonNull(a[2].ref());
    const int offset = a[3].i();
    const auto length = static_cast<size_t>(end - start);
    if (offset < 0 || static_cast<uint64_t>(offset) + length > vm.ArrayLength(dest)) {
      vm.Fail("Ljava/lang/ArrayIndexOutOfBoundsException;");
    }
    if (dest.type->descriptor == "[C") {
      vm.WritePrimitiveArray(dest, offset * sizeof(char16_t),
                             {reinterpret_cast<const uint8_t*>(self->text.data() + start), length * sizeof(char16_t)});
    } else {
      for (size_t i = 0; i < length; ++i)
        vm.StoreArrayElement(dest, offset + i, Value::Int(self->text[start + i]));
    }
    return Value{};
  });
  const Builtin bytes = [](Runtime& vm, Object* self, Values a) {
    Encoding encoding = Encoding::Utf8;
    if (!a.empty()) {
      const auto& name = vm.NonNull(a[0].ref()).text;
      const auto found = FindEncoding(name);
      if (!found) vm.Fail("Ljava/io/UnsupportedEncodingException;", EncodeUtf8(name));
      encoding = *found;
    }
    const auto text = EncodeString(self->text, encoding);
    Object* array = vm.NewArray(vm.linker.Resolve("[B"), text.size());
    vm.WritePrimitiveArray(*array, 0, {reinterpret_cast<const uint8_t*>(text.data()), text.size()});
    return Value::Ref(array);
  };
  add("getBytes", "()[B", bytes);
  add("getBytes", "(Ljava/nio/charset/Charset;)[B", bytes);
  add("getBytes", "(Ljava/lang/String;)[B", bytes);
  for (char kind : std::string_view("ZCIJFD")) {
    cl.AddMethod(str, "valueOf", std::string("(") + kind + ")Ljava/lang/String;", art::kAccStatic,
        [kind](Runtime& vm, Object*, Values a) { return StringValue(vm, PrimitiveText(kind, a[0])); });
  }
  cl.AddMethod(str, "valueOf", "(Ljava/lang/Object;)Ljava/lang/String;", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) {
        return a[0].ref() ? CallVirtual(vm, a[0].ref(), "toString", "()Ljava/lang/String;")
                          : Value::Ref(vm.InternLiteral(u"null"));
      });
  cl.AddMethod(str, "format", "(Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;", art::kAccStatic, Format);
  cl.AddMethod(str, "format", "(Ljava/util/Locale;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;", art::kAccStatic, Format);
  auto& locale = cl.Define("Ljava/util/Locale;", kObject, art::kAccFinal,
      {"Ljava/lang/Cloneable;", "Ljava/io/Serializable;"});
  for (auto field : {"language", "country", "script", "variant"}) {
    cl.AddField(locale, field, kString, false);
  }
  for (auto name : {"ROOT", "US", "ENGLISH", "UK", "CHINESE", "CHINA", "TAIWAN",
                    "SIMPLIFIED_CHINESE", "TRADITIONAL_CHINESE", "JAPANESE", "JAPAN",
                    "KOREAN", "KOREA", "FRENCH", "FRANCE", "GERMAN", "GERMANY"}) {
    cl.AddField(locale, name, locale.descriptor, true);
  }
  auto& default_locale = cl.AddField(locale, "defaultLocale", locale.descriptor, true);
  auto& default_display = cl.AddField(locale, "defaultDisplayLocale", locale.descriptor, true);
  auto& default_format = cl.AddField(locale, "defaultFormatLocale", locale.descriptor, true);
  const auto set_locale = [&locale](Runtime& vm, Object& obj, std::u16string_view lang,
                                    std::u16string_view country, std::u16string_view script = {},
                                    std::u16string_view variant = {}) {
    std::u16string lower(lang), upper(country);
    for (char16_t& c : lower) if (c >= 'A' && c <= 'Z') c = static_cast<char16_t>(c + 32);
    for (char16_t& c : upper) if (c >= 'a' && c <= 'z') c = static_cast<char16_t>(c - 32);
    auto set = [&](std::string_view name, std::u16string_view v) {
      obj.SetField(locale.fields.at(MemberKey(name, kString)).slot,
                   Value::Ref(vm.InternLiteral(std::u16string(v))));
    };
    set("language", lower);
    set("country", upper);
    set("script", script);
    set("variant", variant);
  };
  const auto get_locale_field = [&locale](const Object& obj, std::string_view name) -> std::u16string_view {
    Object* s = obj.fields[locale.fields.at(MemberKey(name, kString)).slot].ref();
    return s ? std::u16string_view(s->text) : std::u16string_view{};
  };
  const auto make_locale = [&locale, set_locale](Runtime& vm, std::u16string_view lang,
                                                 std::u16string_view country) {
    Object* obj = vm.heap.Allocate(vm, locale);
    set_locale(vm, *obj, lang, country);
    return obj;
  };
  cl.AddMethod(locale, "<clinit>", "()V", art::kAccStatic, [&locale, make_locale](Runtime& vm, Object*, Values) {
    auto put = [&](std::string_view name, Object* obj) {
      locale.fields.at(MemberKey(name, locale.descriptor)).value = Value::Ref(obj);
    };
    put("ROOT", make_locale(vm, u"", u""));
    put("ENGLISH", make_locale(vm, u"en", u""));
    Object* us = make_locale(vm, u"en", u"US");
    put("US", us);
    put("defaultLocale", us);
    put("UK", make_locale(vm, u"en", u"GB"));
    put("CHINESE", make_locale(vm, u"zh", u""));
    Object* cn = make_locale(vm, u"zh", u"CN");
    put("CHINA", cn);
    put("SIMPLIFIED_CHINESE", cn);
    Object* tw = make_locale(vm, u"zh", u"TW");
    put("TAIWAN", tw);
    put("TRADITIONAL_CHINESE", tw);
    put("JAPANESE", make_locale(vm, u"ja", u""));
    put("JAPAN", make_locale(vm, u"ja", u"JP"));
    put("KOREAN", make_locale(vm, u"ko", u""));
    put("KOREA", make_locale(vm, u"ko", u"KR"));
    put("FRENCH", make_locale(vm, u"fr", u""));
    put("FRANCE", make_locale(vm, u"fr", u"FR"));
    put("GERMAN", make_locale(vm, u"de", u""));
    put("GERMANY", make_locale(vm, u"de", u"DE"));
    return Value{};
  });
  cl.AddMethod(locale, "<init>", "(Ljava/lang/String;)V", 0, [set_locale](Runtime& vm, Object* self, Values a) {
    set_locale(vm, *self, vm.NonNull(a[0].ref()).text, u"");
    return Value{};
  });
  cl.AddMethod(locale, "<init>", "(Ljava/lang/String;Ljava/lang/String;)V", 0,
      [set_locale](Runtime& vm, Object* self, Values a) {
        set_locale(vm, *self, vm.NonNull(a[0].ref()).text, vm.NonNull(a[1].ref()).text);
        return Value{};
      });
  cl.AddMethod(locale, "<init>", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V", 0,
      [set_locale](Runtime& vm, Object* self, Values a) {
        set_locale(vm, *self, vm.NonNull(a[0].ref()).text, vm.NonNull(a[1].ref()).text, u"",
                   vm.NonNull(a[2].ref()).text);
        return Value{};
      });
  for (auto [method, field] : std::array<std::pair<std::string_view, std::string_view>, 4>{{
      {"getLanguage", "language"}, {"getCountry", "country"},
      {"getScript", "script"}, {"getVariant", "variant"}}}) {
    cl.AddMethod(locale, method, "()Ljava/lang/String;", 0, [&locale, field](Runtime&, Object* self, Values) {
      return self->fields[locale.fields.at(MemberKey(field, kString)).slot];
    });
  }
  cl.AddMethod(locale, "getDefault", "()Ljava/util/Locale;", art::kAccStatic, [&default_locale](Runtime&, Object*, Values) {
    return default_locale.value;
  });
  cl.AddMethod(locale, "setDefault", "(Ljava/util/Locale;)V", art::kAccStatic,
      [&default_locale, &default_display, &default_format](Runtime& vm, Object*, Values a) {
        default_locale.value = default_display.value = default_format.value = Value::Ref(&vm.NonNull(a[0].ref()));
        return Value{};
      });
  cl.AddMethod(locale, "forLanguageTag", "(Ljava/lang/String;)Ljava/util/Locale;", art::kAccStatic,
      [&locale, set_locale](Runtime& vm, Object*, Values a) {
        std::u16string tag = vm.NonNull(a[0].ref()).text;
        std::vector<std::u16string> parts;
        size_t pos = 0;
        while (pos <= tag.size()) {
          size_t next = tag.find(u'-', pos);
          if (next == std::u16string::npos) next = tag.size();
          parts.push_back(tag.substr(pos, next - pos));
          if (next == tag.size()) break;
          pos = next + 1;
        }
        std::u16string lang = parts.empty() ? u"" : parts[0];
        if (lang == u"und") lang.clear();
        std::u16string script, region, variant;
        size_t idx = 1;
        if (idx < parts.size() && parts[idx].size() == 4) {
          script = parts[idx++];
        }
        if (idx < parts.size() && (parts[idx].size() == 2 || parts[idx].size() == 3)) {
          region = parts[idx++];
        }
        if (idx < parts.size()) variant = parts[idx];
        Object* obj = vm.heap.Allocate(vm, locale);
        set_locale(vm, *obj, lang, region, script, variant);
        return Value::Ref(obj);
      });
  cl.AddMethod(locale, "toLanguageTag", "()Ljava/lang/String;", 0,
      [get_locale_field](Runtime& vm, Object* self, Values) {
        std::u16string out(get_locale_field(*self, "language"));
        if (out.empty()) out = u"und";
        if (auto s = get_locale_field(*self, "script"); !s.empty()) { out.push_back(u'-'); out += s; }
        if (auto c = get_locale_field(*self, "country"); !c.empty()) { out.push_back(u'-'); out += c; }
        if (auto v = get_locale_field(*self, "variant"); !v.empty()) { out.push_back(u'-'); out += v; }
        return StringValue(vm, std::move(out));
      });
  cl.AddMethod(locale, "toString", "()Ljava/lang/String;", 0,
      [get_locale_field](Runtime& vm, Object* self, Values) {
        std::u16string out(get_locale_field(*self, "language"));
        if (auto c = get_locale_field(*self, "country"); !c.empty()) { out.push_back(u'_'); out += c; }
        if (auto v = get_locale_field(*self, "variant"); !v.empty()) { out.push_back(u'_'); out += v; }
        return StringValue(vm, std::move(out));
      });
  cl.AddMethod(locale, "equals", "(Ljava/lang/Object;)Z", 0,
      [&locale, get_locale_field](Runtime&, Object* self, Values a) {
        Object* other = a[0].ref();
        if (!other || other->type != &locale) return Value::Int(0);
        return Value::Int(get_locale_field(*self, "language") == get_locale_field(*other, "language") &&
                          get_locale_field(*self, "country") == get_locale_field(*other, "country") &&
                          get_locale_field(*self, "script") == get_locale_field(*other, "script") &&
                          get_locale_field(*self, "variant") == get_locale_field(*other, "variant"));
      });
  cl.AddMethod(locale, "hashCode", "()I", 0, [get_locale_field](Runtime&, Object* self, Values) {
    int32_t h = 0;
    for (auto f : {"language", "country", "script", "variant"}) {
      for (char16_t c : get_locale_field(*self, f)) h = h * 31 + c;
    }
    return Value::Int(h);
  });
  cl.AddMethod(locale, "clone", "()Ljava/lang/Object;", 0, [](Runtime&, Object* self, Values) {
    return Value::Ref(self);
  });

  auto& appendable = cl.Define("Ljava/lang/Appendable;", kObject, kInterface);
  for (auto parameters : {"(C)", "(Ljava/lang/CharSequence;)", "(Ljava/lang/CharSequence;II)"}) {
    cl.AddMethod(appendable, "append", std::string(parameters) + appendable.descriptor, art::kAccAbstract);
  }
  for (auto name : {"Ljava/lang/StringBuilder;", "Ljava/lang/StringBuffer;"}) {
    auto& builder = cl.Define(name, kObject, art::kAccFinal,
        {"Ljava/lang/CharSequence;", "Ljava/lang/Appendable;", "Ljava/io/Serializable;"});
    cl.AddMethod(builder, "<init>", "()V", 0, Void);
    cl.AddMethod(builder, "<init>", "(I)V", 0, [](Runtime& vm, Object* self, Values a) {
      if (a[0].i() < 0) vm.Fail("Ljava/lang/NegativeArraySizeException;");
      self->text.reserve(a[0].i());
      self->SyncJitText();
      return Value{};
    });
    for (auto sig : {"(Ljava/lang/String;)V", "(Ljava/lang/CharSequence;)V"}) {
      cl.AddMethod(builder, "<init>", sig, 0, [](Runtime& vm, Object* self, Values a) {
        self->SetText(JavaText(vm, &vm.NonNull(a[0].ref())));
        return Value{};
      });
    }
    cl.AddMethod(builder, "length", "()I", 0, str.methods.at(MemberKey("length", "()I")).builtin);
    cl.AddMethod(builder, "charAt", "(I)C", 0, str.methods.at(MemberKey("charAt", "(I)C")).builtin);
    for (const auto* method : {"indexOf", "lastIndexOf"})
      for (const auto* signature : {"(Ljava/lang/String;)I", "(Ljava/lang/String;I)I"})
        cl.AddMethod(builder, method, signature, 0, str.methods.at(MemberKey(method, signature)).builtin);
    const Builtin copy_substring = [](Runtime& vm, Object* self, Values a) {
      const auto end = a.size() == 1 ? static_cast<int32_t>(self->text.size()) : a[1].i();
      return StringValue(vm, std::u16string(Substring(vm, *self, a[0].i(), end)));
    };
    cl.AddMethod(builder, "substring", "(I)Ljava/lang/String;", 0, copy_substring);
    cl.AddMethod(builder, "substring", "(II)Ljava/lang/String;", 0, copy_substring);
    cl.AddMethod(builder, "subSequence", "(II)Ljava/lang/CharSequence;", 0, copy_substring);
    cl.AddMethod(builder, "toString", "()Ljava/lang/String;", 0,
        [](Runtime& vm, Object* self, Values) { return StringValue(vm, self->text); });
    cl.AddMethod(builder, "reverse", std::string("()") + name, 0, [](Runtime&, Object* self, Values) {
      auto& text = self->text;
      std::ranges::reverse(text);
      for (size_t i = 1; i < text.size(); ++i) {
        if (text[i - 1] >= 0xdc00 && text[i - 1] <= 0xdfff && text[i] >= 0xd800 && text[i] <= 0xdbff) {
          std::swap(text[i - 1], text[i]);
          ++i;
        }
      }
      self->SyncJitText();
      return Value::Ref(self);
    });
    cl.AddMethod(builder, "setLength", "(I)V", 0, [](Runtime& vm, Object* self, Values a) {
      if (a[0].i() < 0) vm.Fail("Ljava/lang/StringIndexOutOfBoundsException;");
      self->text.resize(a[0].i(), u'\0');
      self->SyncJitText();
      return Value{};
    });
    cl.AddMethod(builder, "delete", std::string("(II)") + name, 0, [](Runtime& vm, Object* self, Values a) {
      const int32_t end = std::min<int32_t>(self->text.size(), a[1].i());
      const auto length = Substring(vm, *self, a[0].i(), end).size();
      self->text.erase(a[0].i(), length);
      self->SyncJitText();
      return Value::Ref(self);
    });
    cl.AddMethod(builder, "replace", std::string("(IILjava/lang/String;)") + name, 0,
        [](Runtime& vm, Object* self, Values args) {
          const int32_t end = std::min<int32_t>(self->text.size(), args[1].i());
          const int32_t start = args[0].i();
          const auto length = Substring(vm, *self, start, end).size();
          const auto& replacement = vm.NonNull(args[2].ref()).text;
          self->text.replace(start, length, replacement);
          self->SyncJitText();
          return Value::Ref(self);
        });
    cl.AddMethod(builder, "deleteCharAt", std::string("(I)") + name, 0,
        [](Runtime& vm, Object* self, Values a) {
          const size_t index = static_cast<uint32_t>(a[0].i());
          if (index >= self->text.size()) vm.Fail("Ljava/lang/StringIndexOutOfBoundsException;");
          self->text.erase(index, 1);
          self->SyncJitText();
          return Value::Ref(self);
        });
    cl.AddMethod(builder, "setCharAt", "(IC)V", 0, [](Runtime& vm, Object* self, Values a) {
      const size_t index = static_cast<uint32_t>(a[0].i());
      if (index >= self->text.size()) vm.Fail("Ljava/lang/StringIndexOutOfBoundsException;");
      self->text[index] = static_cast<char16_t>(a[1].i());
      self->SyncJitText();
      return Value{};
    });
    cl.AddMethod(builder, "appendCodePoint", std::string("(I)") + name, 0,
        [](Runtime& vm, Object* self, Values a) {
          const auto point = CodePoint(a[0].i());
          if (point.empty()) vm.Fail("Ljava/lang/IllegalArgumentException;");
          self->text += point;
          self->SyncJitText();
          return Value::Ref(self);
        });
    for (std::string_view parameter : {"Ljava/lang/String;", "Ljava/lang/Object;", "Ljava/lang/CharSequence;",
                                       "Ljava/lang/StringBuffer;", "Ljava/lang/CharSequence;II", "[C", "[CII",
                                       "I", "J", "C", "Z", "F", "D"}) {
      for (bool insert : {false, true}) {
        if (insert && parameter == "Ljava/lang/StringBuffer;") continue;
        const Builtin operation = [insert, parameter](Runtime& vm, Object* self, Values args) {
          const int32_t start = insert ? args[0].i() : static_cast<int32_t>(self->text.size());
          Values a = args.subspan(insert);
          const auto* object = parameter.front() == 'L' ? a[0].ref() : nullptr;
          const auto* string = object && object->type == vm.string_class ? &object->text : nullptr;
          std::u16string converted;
          if (!string) {
            if (parameter.front() == '[') {
              const auto& chars = vm.NonNull(a[0].ref());
              converted = CharSlice(vm, chars, a.size() == 1 ? 0 : a[1].i(),
                                    a.size() == 1 ? vm.ArrayLength(chars) : a[2].i());
            } else if (parameter.starts_with("Ljava/lang/CharSequence;")) {
              converted = SequenceText(vm, a[0].ref());
            } else if (parameter.front() == 'L') {
              converted = JavaText(vm, a[0].ref());
            } else {
              converted = PrimitiveText(parameter.front(), a[0]);
            }
          }
          // Keep range appends proportional to the slice, even when the
          // input is a large document and only a few characters are needed.
          std::u16string_view value = string ? *string : converted;
          if (parameter == "Ljava/lang/CharSequence;II") {
            const auto first = a[1].i(), end = a[2].i();
            if (first < 0 || first > end || static_cast<size_t>(end) > value.size()) {
              vm.Fail("Ljava/lang/IndexOutOfBoundsException;");
            }
            value = value.substr(first, end - first);
          }
          if (start < 0 || static_cast<size_t>(start) > self->text.size()) {
            vm.Fail("Ljava/lang/StringIndexOutOfBoundsException;");
          }
          self->text.insert(start, value);
          self->SyncJitText();
          return Value::Ref(self);
        };
        const std::string signature = (insert ? "(I" : "(") + std::string(parameter) + ")";
        cl.AddMethod(builder, insert ? "insert" : "append", signature + name, 0, operation);
        if (!insert && (parameter == "C" || parameter.starts_with("Ljava/lang/CharSequence;"))) {
          cl.AddMethod(builder, "append", signature + appendable.descriptor, 0, operation);
        }
      }
    }
  }
}

bool IsLetter(uint32_t cp) {
  const auto* letter = std::ranges::lower_bound(unicode::kLetters, cp, {}, &unicode::CodePointRange::last);
  return letter != std::end(unicode::kLetters) && letter->first <= cp;
}

int DecimalDigit(uint32_t cp) {
  if (cp < 128) return cp >= '0' && cp <= '9' ? static_cast<int>(cp - '0') : -1;
  const auto* next = std::ranges::upper_bound(unicode::kDigitZeros, cp);
  if (next == std::begin(unicode::kDigitZeros) || cp - next[-1] >= 10) return -1;
  return cp - next[-1];
}

int Digit(uint32_t ch) {
  if (ch >= u'a' && ch <= u'z') return ch - u'a' + 10;
  if (ch >= u'A' && ch <= u'Z') return ch - u'A' + 10;
  if (ch >= 0xff21 && ch <= 0xff3a) return ch - 0xff21 + 10;
  if (ch >= 0xff41 && ch <= 0xff5a) return ch - 0xff41 + 10;
  return DecimalDigit(ch);
}

template<class T> std::optional<T> ParseDigits(std::u16string_view text, int radix, bool negative) {
  using Unsigned = std::make_unsigned_t<T>;
  if (text.empty() || radix < 2 || radix > 36) return std::nullopt;
  const Unsigned max = static_cast<Unsigned>(std::numeric_limits<T>::max()) + negative;
  Unsigned result = 0;
  for (const char16_t ch : text) {
    const int digit = Digit(ch);
    if (digit < 0 || digit >= radix || result > (max - digit) / radix) return std::nullopt;
    result = result * radix + digit;
  }
  return static_cast<T>(negative ? Unsigned{0} - result : result);
}

template<class T> T ParseInteger(Runtime& vm, Object* str, int radix) {
  if (!str) vm.Fail("Ljava/lang/NumberFormatException;", "Cannot parse null string");
  const auto& text = str->text;
  const bool negative = text.starts_with(u'-');
  const bool sign = negative || text.starts_with(u'+');
  if (const auto result = ParseDigits<T>(std::u16string_view(text).substr(sign), radix, negative)) {
    return *result;
  }
  vm.Fail("Ljava/lang/NumberFormatException;", EncodeUtf8(text));
}

// The primitive wrapper intrinsics use the radix prefixes of libcore Integer.decode.
template<class T> std::optional<T> DecodeInteger(std::u16string_view text) {
  const bool negative = text.starts_with(u'-');
  if (negative || text.starts_with(u'+')) text.remove_prefix(1);
  int radix = 10;
  if (text.starts_with(u"0x") || text.starts_with(u"0X")) {
    radix = 16;
    text.remove_prefix(2);
  } else if (text.starts_with(u'#')) {
    radix = 16;
    text.remove_prefix(1);
  } else if (text.size() > 1 && text.starts_with(u'0')) {
    radix = 8;
    text.remove_prefix(1);
  }
  return ParseDigits<T>(text, radix, negative);
}

template<class T> std::optional<T> IntegerProperty(Runtime& vm, Object* key) {
  if (!key || key->text.empty()) return std::nullopt;
  const auto entry = vm.system_properties.find(EncodeUtf8(key->text, false));
  return entry == vm.system_properties.end() ? std::nullopt : DecodeInteger<T>(DecodeUtf8(entry->second));
}

std::string BoxText(char type, Value value) {
  switch (type) {
    case 'J': return NumberText(value.j());
    case 'F': return NumberText(value.f());
    case 'D': return NumberText(value.d());
    case 'Z': return value.i() ? "true" : "false";
    case 'C': return EncodeUtf8(std::u16string(1, value.i()));
    default: return NumberText(value.i());
  }
}

template<class Real> Real ParseReal(Runtime& vm, Object* object) {
  if (!object) vm.Fail("Ljava/lang/NullPointerException;");
  std::u16string_view input = object->text;
  while (!input.empty() && input.front() <= 0x20) input.remove_prefix(1);
  while (!input.empty() && input.back() <= 0x20) input.remove_suffix(1);
  auto magnitude = input;
  const bool signed_value = !input.empty() && (input.front() == u'-' || input.front() == u'+');
  if (signed_value) magnitude.remove_prefix(1);
  if (magnitude == u"NaN") return std::numeric_limits<Real>::quiet_NaN();
  if (magnitude == u"Infinity") {
    return input.front() == u'-' ? -std::numeric_limits<Real>::infinity() : std::numeric_limits<Real>::infinity();
  }
  const auto invalid = [&] { vm.Fail("Ljava/lang/NumberFormatException;", EncodeUtf8(object->text)); };
  if (magnitude.empty() || !std::u16string_view(u".0123456789").contains(magnitude.front())) invalid();
  if (std::u16string_view(u"fFdD").contains(input.back())) input.remove_suffix(1);
  if (magnitude.starts_with(u"0x") || magnitude.starts_with(u"0X")) {
    if (input.find_first_of(u"pP") == input.npos) invalid();
  }
  const auto text = EncodeUtf8(input, false);
  char* end = nullptr;
  Real result;
  if constexpr (std::is_same_v<Real, float>) result = std::strtof(text.c_str(), &end);
  else result = std::strtod(text.c_str(), &end);
  if (end == text.data() || end != text.data() + text.size()) invalid();
  return result;
}

template<class Target> Target NumberCast(Value value, char from) {
  if (from == 'J') return static_cast<Target>(value.j());
  if (from != 'F' && from != 'D') return static_cast<Target>(value.i());
  const double real = from == 'D' ? value.d() : value.f();
  if constexpr (std::is_integral_v<Target>) {
    if (std::isnan(real)) return 0;
    if (real >= static_cast<double>(std::numeric_limits<Target>::max())) return std::numeric_limits<Target>::max();
    if (real <= static_cast<double>(std::numeric_limits<Target>::min())) return std::numeric_limits<Target>::min();
  }
  return static_cast<Target>(real);
}

template<class T> int BoxCompare(T left, T right) {
  if constexpr (std::is_floating_point_v<T>) {
    if (std::isnan(left)) return !std::isnan(right);
    if (std::isnan(right)) return -1;
    if (left == 0 && right == 0) return std::signbit(right) - std::signbit(left);
  }
  return (left > right) - (left < right);
}

int CompareBoxes(char kind, Value left, Value right) {
  if (kind == 'J') return BoxCompare(left.j(), right.j());
  if (kind == 'D') return BoxCompare(left.d(), right.d());
  if (kind == 'F') return BoxCompare(left.f(), right.f());
  return BoxCompare(left.i(), right.i());
}

void InstallNumbers(Runtime& vm) {
  auto& cl = vm.linker;
  auto& number_cls = cl.Define("Ljava/lang/Number;", kObject, art::kAccAbstract, {"Ljava/io/Serializable;"});
  cl.AddMethod(number_cls, "<init>", "()V", 0, Void);
  for (const auto& [name, sig] : {std::pair{"intValue", "()I"}, {"longValue", "()J"},
                                  {"floatValue", "()F"}, {"doubleValue", "()D"}}) {
    cl.AddMethod(number_cls, name, sig, art::kAccAbstract);
  }
  for (bool is_byte : {true, false}) {
    cl.AddMethod(number_cls, is_byte ? "byteValue" : "shortValue", is_byte ? "()B" : "()S", 0,
        [is_byte](Runtime& vm, Object* self, Values) {
          return Normalize(CallVirtual(vm, self, "intValue", "()I"), is_byte ? 'B' : 'S');
        });
  }
  struct Box {
    const char* type;
    const char* accessor;
    char primitive;
    const char* generic_signature;
  };
  std::array<Class*, 128> classes{};
  for (const auto& box : {
      Box{"Ljava/lang/Integer;", "intValue", 'I',
          "Ljava/lang/Number;Ljava/lang/Comparable<Ljava/lang/Integer;>;Ljava/io/Serializable;"},
      Box{"Ljava/lang/Long;", "longValue", 'J',
          "Ljava/lang/Number;Ljava/lang/Comparable<Ljava/lang/Long;>;Ljava/io/Serializable;"},
      Box{"Ljava/lang/Boolean;", "booleanValue", 'Z',
          "Ljava/lang/Object;Ljava/lang/Comparable<Ljava/lang/Boolean;>;Ljava/io/Serializable;"},
      Box{"Ljava/lang/Float;", "floatValue", 'F',
          "Ljava/lang/Number;Ljava/lang/Comparable<Ljava/lang/Float;>;Ljava/io/Serializable;"},
      Box{"Ljava/lang/Double;", "doubleValue", 'D',
          "Ljava/lang/Number;Ljava/lang/Comparable<Ljava/lang/Double;>;Ljava/io/Serializable;"},
      Box{"Ljava/lang/Character;", "charValue", 'C',
          "Ljava/lang/Object;Ljava/lang/Comparable<Ljava/lang/Character;>;Ljava/io/Serializable;"},
      Box{"Ljava/lang/Short;", "shortValue", 'S',
          "Ljava/lang/Number;Ljava/lang/Comparable<Ljava/lang/Short;>;Ljava/io/Serializable;"},
      Box{"Ljava/lang/Byte;", "byteValue", 'B',
          "Ljava/lang/Number;Ljava/lang/Comparable<Ljava/lang/Byte;>;Ljava/io/Serializable;"}}) {
    const char type = box.primitive;
    const bool number = type != 'Z' && type != 'C';
    const std::string arg = std::string("(") + type + ")";
    auto& cls = cl.Define(box.type, number ? "Ljava/lang/Number;" : kObject, art::kAccFinal,
                         {"Ljava/lang/Comparable;", "Ljava/io/Serializable;"});
    cls.builtin_generic_signature = box.generic_signature;
    classes[type] = &cls;
    cl.AddMethod(cls, "<init>", arg + "V", 0, [type](Runtime&, Object* self, Values a) {
      self->payload = Normalize(a[0], type);
      return Value{};
    });
    cl.AddMethod(cls, box.accessor, std::string("()") + type, 0,
        [](Runtime&, Object* self, Values) { return self->payload.Get(); });
    if (number) {
      if (type != 'I') cl.AddMethod(cls, "intValue", "()I", 0, [type](Runtime&, Object* self, Values) {
        return Value::Int(NumberCast<int32_t>(self->payload.Get(), type));
      });
      if (type != 'J') cl.AddMethod(cls, "longValue", "()J", 0, [type](Runtime&, Object* self, Values) {
        return Value::Long(NumberCast<int64_t>(self->payload.Get(), type));
      });
      if (type != 'F') cl.AddMethod(cls, "floatValue", "()F", 0, [type](Runtime&, Object* self, Values) {
        return Value::Float(NumberCast<float>(self->payload.Get(), type));
      });
      if (type != 'D') cl.AddMethod(cls, "doubleValue", "()D", 0, [type](Runtime&, Object* self, Values) {
        return Value::Double(NumberCast<double>(self->payload.Get(), type));
      });
    }
    const Builtin compare = [type](Runtime& vm, Object* self, Values a) {
      const auto& other = vm.NonNull(a[0].ref());
      if (other.type != self->type) vm.Fail("Ljava/lang/ClassCastException;", other.type->descriptor);
      return Value::Int(CompareBoxes(type, self->payload.Get(), other.payload.Get()));
    };
    cl.AddMethod(cls, "compareTo", "(" + cls.descriptor + ")I", 0, compare);
    cl.AddMethod(cls, "compareTo", "(Ljava/lang/Object;)I", 0, compare);
    cl.AddMethod(cls, "compare", std::string("(") + type + type + ")I", art::kAccStatic,
        [type](Runtime&, Object*, Values a) { return Value::Int(CompareBoxes(type, a[0], a[1])); });
    if (type == 'B' || type == 'S') {
      const auto unsigned_value = [type](Value a) {
        return static_cast<uint32_t>(a.i()) & (type == 'B' ? 0xffu : 0xffffu);
      };
      cl.AddMethod(cls, "toUnsignedInt", arg + "I", art::kAccStatic,
          [unsigned_value](Runtime&, Object*, Values a) { return Value::Int(unsigned_value(a[0])); });
      cl.AddMethod(cls, "toUnsignedLong", arg + "J", art::kAccStatic,
          [unsigned_value](Runtime&, Object*, Values a) { return Value::Long(unsigned_value(a[0])); });
    }
    cl.AddMethod(cls, "toString", "()Ljava/lang/String;", 0, [type](Runtime& vm, Object* self, Values) {
      return StringValue(vm, BoxText(type, self->payload.Get()));
    });
    cl.AddMethod(cls, "toString", arg + "Ljava/lang/String;", art::kAccStatic,
        [type](Runtime& vm, Object*, Values a) { return StringValue(vm, BoxText(type, a[0])); });
    cl.AddMethod(cls, "equals", "(Ljava/lang/Object;)Z", 0, [type](Runtime&, Object* self, Values a) {
      const Object* other = a[0].ref();
      if (!other || other->type != self->type) return Value::Int(0);
      const Value left = self->payload.Get(), right = other->payload.Get();
      if (type == 'F' && std::isnan(left.f()) && std::isnan(right.f())) return Value::Int(1);
      if (type == 'D' && std::isnan(left.d()) && std::isnan(right.d())) return Value::Int(1);
      return Value::Int(left.bits() == right.bits());
    });
    const auto hash = [type](Value value) {
      uint64_t bits = value.bits();
      if (type == 'Z') return Value::Int(bits ? 1231 : 1237);
      if (type == 'F' && std::isnan(value.f())) bits = 0x7fc00000u;
      if (type == 'D' && std::isnan(value.d())) bits = 0x7ff8000000000000ull;
      return Value::Int(static_cast<uint32_t>(bits ^ (bits >> 32)));
    };
    cl.AddMethod(cls, "hashCode", "()I", 0,
        [hash](Runtime&, Object* self, Values) { return hash(self->payload.Get()); });
    cl.AddMethod(cls, "hashCode", arg + "I", art::kAccStatic,
        [hash](Runtime&, Object*, Values a) { return hash(a[0]); });
    auto& primitive = cl.AddField(cls, "TYPE", "Ljava/lang/Class;", true);
    auto& cache = cl.AddField(cls, "cache", "[Ljava/lang/Object;", true);
    Field* canonical_false = type == 'Z' ? &cl.AddField(cls, "FALSE", box.type, true) : nullptr;
    Field* canonical_true = type == 'Z' ? &cl.AddField(cls, "TRUE", box.type, true) : nullptr;
    cl.AddMethod(cls, "<clinit>", "()V", art::kAccStatic,
        [type, &cls, &primitive, canonical_false, canonical_true](Runtime& vm, Object*, Values) {
          primitive.value = Value::Ref(vm.ClassObject(vm.linker.Resolve(std::string(1, type))));
          if (canonical_false) {
            canonical_false->value = Value::Ref(vm.heap.Allocate(vm, cls));
            Object* yes = vm.heap.Allocate(vm, cls);
            yes->payload = Value::Int(1);
            canonical_true->value = Value::Ref(yes);
          }
          return Value{};
        });
    auto& box_value = cl.AddMethod(cls, "valueOf", arg + box.type, art::kAccStatic,
        [type, &cls, &cache, canonical_false, canonical_true](Runtime& vm, Object*, Values a) {
          if (canonical_false) return a[0].i() ? canonical_true->value : canonical_false->value;
          Value val = Normalize(a[0], type);
          const int64_t num = type == 'J' ? val.j() : val.i();
          const bool cached = type != 'F' && type != 'D' && num >= (type == 'C' ? 0 : -128) && num <= 127;
          Object* boxes = nullptr;
          if (cached) {
            if (!cache.value.ref()) {
              cache.value = Value::Ref(vm.NewArray(vm.linker.Resolve("[Ljava/lang/Object;"), 256));
            }
            boxes = cache.value.ref();
            if (auto* boxed = boxes->ReferenceArray()[num + 128]) return Value::Ref(boxed);
          }
          Object* obj = vm.heap.Allocate(vm, cls);
          obj->payload = val;
          if (boxes) boxes->SetReferenceElement(num + 128, obj);
          return Value::Ref(obj);
        });
    if (type != 'C') {
      cl.AddMethod(cls, "valueOf", "(Ljava/lang/String;)" + cls.descriptor, art::kAccStatic,
          [type, &box_value](Runtime& vm, Object*, Values a) {
            Value value;
            switch (type) {
              case 'F': value = Value::Float(ParseReal<float>(vm, a[0].ref())); break;
              case 'D': value = Value::Double(ParseReal<double>(vm, a[0].ref())); break;
              case 'J': value = Value::Long(ParseInteger<int64_t>(vm, a[0].ref(), 10)); break;
              case 'I': value = Value::Int(ParseInteger<int32_t>(vm, a[0].ref(), 10)); break;
              case 'S': value = Value::Int(ParseInteger<int16_t>(vm, a[0].ref(), 10)); break;
              case 'B': value = Value::Int(ParseInteger<int8_t>(vm, a[0].ref(), 10)); break;
              case 'Z': value = Value::Int(a[0].ref() && CompareText(a[0].ref()->text, u"true", true) == 0); break;
            }
            return vm.Invoke(box_value, nullptr, std::array{value});
          });
    }
  }
  auto& integer = *classes['I'];
  cl.AddMethod(integer, "toUnsignedLong", "(I)J", art::kAccStatic, [](Runtime&, Object*, Values a) {
    return Value::Long(static_cast<uint32_t>(a[0].i()));
  });
  cl.AddMethod(integer, "highestOneBit", "(I)I", art::kAccStatic, [](Runtime&, Object*, Values a) {
    return Value::Int(std::bit_cast<int32_t>(std::bit_floor(static_cast<uint32_t>(a[0].i()))));
  });
  cl.AddMethod(integer, "lowestOneBit", "(I)I", art::kAccStatic, [](Runtime&, Object*, Values a) {
    const auto bits = static_cast<uint32_t>(a[0].i());
    return Value::Int(std::bit_cast<int32_t>(bits & (0u - bits)));
  });
  cl.AddMethod(integer, "numberOfLeadingZeros", "(I)I", art::kAccStatic, [](Runtime&, Object*, Values a) {
    return Value::Int(std::countl_zero(static_cast<uint32_t>(a[0].i())));
  });
  cl.AddMethod(integer, "numberOfTrailingZeros", "(I)I", art::kAccStatic, [](Runtime&, Object*, Values a) {
    return Value::Int(std::countr_zero(static_cast<uint32_t>(a[0].i())));
  });
  cl.AddMethod(integer, "bitCount", "(I)I", art::kAccStatic, [](Runtime&, Object*, Values a) {
    return Value::Int(std::popcount(static_cast<uint32_t>(a[0].i())));
  });
  cl.AddMethod(*classes['J'], "numberOfTrailingZeros", "(J)I", art::kAccStatic, [](Runtime&, Object*, Values a) {
    return Value::Int(std::countr_zero(static_cast<uint64_t>(a[0].j())));
  });
  cl.AddMethod(integer, "rotateLeft", "(II)I", art::kAccStatic, [](Runtime&, Object*, Values a) {
    return Value::Int(std::bit_cast<int32_t>(std::rotl(static_cast<uint32_t>(a[0].i()), a[1].i())));
  });
  cl.AddMethod(integer, "rotateRight", "(II)I", art::kAccStatic, [](Runtime&, Object*, Values a) {
    return Value::Int(std::bit_cast<int32_t>(std::rotr(static_cast<uint32_t>(a[0].i()), a[1].i())));
  });
  cl.AddMethod(integer, "signum", "(I)I", art::kAccStatic, [](Runtime&, Object*, Values a) {
    const auto value = a[0].i();
    return Value::Int((value > 0) - (value < 0));
  });
  auto& lng = *classes['J'];
  cl.AddMethod(lng, "signum", "(J)I", art::kAccStatic, [](Runtime&, Object*, Values a) {
    const auto value = a[0].j();
    return Value::Int((value > 0) - (value < 0));
  });
  cl.AddMethod(lng, "numberOfLeadingZeros", "(J)I", art::kAccStatic, [](Runtime&, Object*, Values a) {
    return Value::Int(std::countl_zero(static_cast<uint64_t>(a[0].j())));
  });
  const auto radix_text = [](Runtime& vm, int64_t value, int radix) {
    char buffer[65];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value, radix >= 2 && radix <= 36 ? radix : 10);
    return StringValue(vm, std::string_view(buffer, result.ptr));
  };
  cl.AddMethod(integer, "toString", "(II)Ljava/lang/String;", art::kAccStatic,
      [radix_text](Runtime& vm, Object*, Values a) { return radix_text(vm, a[0].i(), a[1].i()); });
  cl.AddMethod(lng, "toString", "(JI)Ljava/lang/String;", art::kAccStatic,
      [radix_text](Runtime& vm, Object*, Values a) { return radix_text(vm, a[0].j(), a[1].i()); });
  cl.AddMethod(lng, "bitCount", "(J)I", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Int(std::popcount(static_cast<uint64_t>(a[0].j()))); });
  cl.AddMethod(lng, "rotateLeft", "(JI)J", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Bits(std::rotl(a[0].bits(), a[1].i())); });
  cl.AddMethod(lng, "rotateRight", "(JI)J", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Bits(std::rotr(a[0].bits(), a[1].i())); });
  const Builtin parse_int = [](Runtime& vm, Object*, Values a) {
    return Value::Int(ParseInteger<int32_t>(vm, a[0].ref(), a.size() > 1 ? a[1].i() : 10));
  };
  const Builtin parse_long = [](Runtime& vm, Object*, Values a) {
    return Value::Long(ParseInteger<int64_t>(vm, a[0].ref(), a.size() > 1 ? a[1].i() : 10));
  };
  const Builtin parse_byte = [](Runtime& vm, Object*, Values a) {
    return Value::Int(ParseInteger<int8_t>(vm, a[0].ref(), a.size() > 1 ? a[1].i() : 10));
  };
  cl.AddMethod(integer, "parseInt", "(Ljava/lang/String;)I", art::kAccStatic, parse_int);
  cl.AddMethod(integer, "parseInt", "(Ljava/lang/String;I)I", art::kAccStatic, parse_int);
  cl.AddMethod(integer, "decode", "(Ljava/lang/String;)Ljava/lang/Integer;", art::kAccStatic,
      [&integer](Runtime& vm, Object*, Values a) {
        const auto& text = vm.NonNull(a[0].ref()).text;
        const auto decoded = DecodeInteger<int32_t>(text);
        if (!decoded) vm.Fail("Ljava/lang/NumberFormatException;", EncodeUtf8(text));
        const auto value = Value::Int(*decoded);
        auto& box = vm.linker.FindMethod(integer, "valueOf", "(I)Ljava/lang/Integer;", true);
        return vm.Invoke(box, nullptr, {&value, 1});
      });
  cl.AddMethod(lng, "parseLong", "(Ljava/lang/String;)J", art::kAccStatic, parse_long);
  cl.AddMethod(lng, "parseLong", "(Ljava/lang/String;I)J", art::kAccStatic, parse_long);
  cl.AddMethod(lng, "decode", "(Ljava/lang/String;)Ljava/lang/Long;", art::kAccStatic,
      [&lng](Runtime& vm, Object*, Values a) {
        const auto& text = vm.NonNull(a[0].ref()).text;
        const auto decoded = DecodeInteger<int64_t>(text);
        if (!decoded) vm.Fail("Ljava/lang/NumberFormatException;", EncodeUtf8(text));
        const auto value = Value::Long(*decoded);
        auto& box = vm.linker.FindMethod(lng, "valueOf", "(J)Ljava/lang/Long;", true);
        return vm.Invoke(box, nullptr, {&value, 1});
      });
  cl.AddMethod(*classes['B'], "parseByte", "(Ljava/lang/String;)B", art::kAccStatic, parse_byte);
  cl.AddMethod(*classes['B'], "parseByte", "(Ljava/lang/String;I)B", art::kAccStatic, parse_byte);
  cl.AddMethod(integer, "getInteger", "(Ljava/lang/String;I)Ljava/lang/Integer;", art::kAccStatic,
      [&integer](Runtime& vm, Object*, Values a) {
        const Value value = Value::Int(IntegerProperty<int32_t>(vm, a[0].ref()).value_or(a[1].i()));
        auto& box = vm.linker.FindMethod(integer, "valueOf", "(I)Ljava/lang/Integer;", true);
        return vm.Invoke(box, nullptr, {&value, 1});
      });
  cl.AddMethod(lng, "getLong", "(Ljava/lang/String;J)Ljava/lang/Long;", art::kAccStatic,
      [&lng](Runtime& vm, Object*, Values a) {
        const Value value = Value::Long(IntegerProperty<int64_t>(vm, a[0].ref()).value_or(a[1].j()));
        auto& box = vm.linker.FindMethod(lng, "valueOf", "(J)Ljava/lang/Long;", true);
        return vm.Invoke(box, nullptr, {&value, 1});
      });
  cl.AddMethod(integer, "toHexString", "(I)Ljava/lang/String;", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) { return StringValue(vm, Hex(static_cast<uint32_t>(a[0].i()))); });
  cl.AddMethod(lng, "toHexString", "(J)Ljava/lang/String;", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) { return StringValue(vm, Hex(a[0].bits())); });
  cl.AddMethod(integer, "toBinaryString", "(I)Ljava/lang/String;", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) {
        char buffer[32];
        const auto result = std::to_chars(buffer, buffer + sizeof(buffer), static_cast<uint32_t>(a[0].i()), 2);
        return StringValue(vm, std::string_view(buffer, result.ptr));
      });
  cl.AddMethod(*classes['Z'], "parseBoolean", "(Ljava/lang/String;)Z", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Int(a[0].ref() && CompareText(a[0].ref()->text, u"true", true) == 0); });
  cl.AddMethod(*classes['Z'], "getBoolean", "(Ljava/lang/String;)Z", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) {
        if (!a[0].ref() || a[0].ref()->text.empty()) return Value::Int(0);
        const auto key = EncodeUtf8(a[0].ref()->text, false);
        const auto entry = vm.system_properties.find(key);
        return Value::Int(entry != vm.system_properties.end() &&
            CompareText(DecodeUtf8(entry->second), u"true", true) == 0);
      });
  auto& character = *classes['C'];
  const Builtin character_type = [](Runtime& vm, Object*, Values a) {
    auto& normalizer = vm.linker.Resolve("Ljava/text/Normalizer;");
    auto& type = vm.linker.FindMethod(normalizer, "characterType", "(I)I", true);
    return vm.Invoke(type, nullptr, a);
  };
  cl.AddMethod(character, "getType", "(I)I", art::kAccStatic, character_type);
  cl.AddMethod(character, "getType", "(C)I", art::kAccStatic, character_type);
  for (const auto* sig : {"(I)Z", "(C)Z"}) {
    for (const bool part : {false, true}) {
      cl.AddMethod(character, part ? "isJavaIdentifierPart" : "isJavaIdentifierStart", sig,
          art::kAccStatic, [part, character_type](Runtime& vm, Object*, Values a) {
            const int cp = a[0].i();
            if (cp < 0 || cp > 0x10ffff) return Value::Int(false);
            const int type = character_type(vm, nullptr, a).i();
            // Character accepts letters, letter numbers, currency symbols and connectors.
            const bool start = (type >= 1 && type <= 5) || type == 10 || type == 26 || type == 23;
            const bool ignorable = cp <= 8 || (cp >= 14 && cp <= 27) ||
                (cp >= 127 && cp <= 159) || type == 16;
            return Value::Int(start || (part && (type == 9 || type == 6 || type == 8 || ignorable)));
          });
    }
  }
  cl.AddMethod(character, "charCount", "(I)I", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Int(a[0].i() >= 0x10000 ? 2 : 1); });
  for (bool high : {true, false}) {
    cl.AddMethod(character, high ? "isHighSurrogate" : "isLowSurrogate", "(C)Z", art::kAccStatic,
        [high](Runtime&, Object*, Values a) {
          return Value::Int((a[0].i() & 0xfc00) == (high ? 0xd800 : 0xdc00));
        });
  }
  cl.AddMethod(character, "toCodePoint", "(CC)I", art::kAccStatic,
      [](Runtime&, Object*, Values a) {
        return Value::Int(0x10000 + (a[0].i() - 0xd800) * 0x400 + a[1].i() - 0xdc00);
      });
  cl.AddMethod(character, "codePointAt", "(Ljava/lang/CharSequence;I)I", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) {
        auto* source = &vm.NonNull(a[0].ref());
        const int index = a[1].i();
        if (source->type == vm.string_class) {
          if (index < 0 || static_cast<size_t>(index) >= source->text.size())
            vm.Fail("Ljava/lang/IndexOutOfBoundsException;");
          size_t offset = index;
          return Value::Int(ReadCodePoint(source->text, offset));
        }
        const int first = CallVirtual(vm, source, "charAt", "(I)C", a.subspan(1)).i();
        if ((first & 0xfc00) == 0xd800 && index + 1 < CallVirtual(vm, source, "length", "()I").i()) {
          const int second = CallVirtual(vm, source, "charAt", "(I)C", std::array{Value::Int(index + 1)}).i();
          if ((second & 0xfc00) == 0xdc00)
            return Value::Int(0x10000 + ((first - 0xd800) << 10) + second - 0xdc00);
        }
        return Value::Int(first);
      });
  cl.AddMethod(character, "codePointBefore", "(Ljava/lang/CharSequence;I)I", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) {
        auto* source = &vm.NonNull(a[0].ref());
        const int index = a[1].i();
        if (index <= 0) vm.Fail("Ljava/lang/IndexOutOfBoundsException;");
        const auto char_at = [&](int at) -> int {
          if (source->type != vm.string_class)
            return CallVirtual(vm, source, "charAt", "(I)C", std::array{Value::Int(at)}).i();
          if (static_cast<size_t>(at) >= source->text.size())
            vm.Fail("Ljava/lang/IndexOutOfBoundsException;");
          return source->text[at];
        };
        const int last = char_at(index - 1);
        if ((last & 0xfc00) == 0xdc00 && index > 1) {
          const int first = char_at(index - 2);
          if ((first & 0xfc00) == 0xd800)
            return Value::Int(0x10000 + ((first - 0xd800) << 10) + last - 0xdc00);
        }
        return Value::Int(last);
      });
  for (auto sig : {"(I)Z", "(C)Z"}) {
    cl.AddMethod(character, "isWhitespace", sig, art::kAccStatic,
        [](Runtime&, Object*, Values a) { return Value::Int(IsWhitespace(a[0].i())); });
    cl.AddMethod(character, "isSpaceChar", sig, art::kAccStatic, [](Runtime&, Object*, Values a) {
      // libcore Character.isSpaceChar selects the Unicode Zs, Zl and Zp categories.
      const int code = a[0].i();
      return Value::Int(code == 0x20 || code == 0xa0 || code == 0x1680 ||
                        (code >= 0x2000 && code <= 0x200a) || code == 0x2028 || code == 0x2029 ||
                        code == 0x202f || code == 0x205f || code == 0x3000);
    });
    cl.AddMethod(character, "isDigit", sig, art::kAccStatic,
        [](Runtime&, Object*, Values a) { return Value::Int(DecimalDigit(a[0].i()) >= 0); });
    cl.AddMethod(character, "isLetter", sig, art::kAccStatic,
        [](Runtime&, Object*, Values a) { return Value::Int(IsLetter(a[0].i())); });
    cl.AddMethod(character, "isUpperCase", sig, art::kAccStatic, [](Runtime&, Object*, Values a) {
      const auto cp = static_cast<uint32_t>(a[0].i());
      const auto* range = std::ranges::lower_bound(unicode::kUppercase, cp, {},
                                                   &unicode::SteppedCodePointRange::last);
      return Value::Int(range != std::end(unicode::kUppercase) && range->first <= cp &&
                        (cp - range->first) % range->step == 0);
    });
    cl.AddMethod(character, "isLetterOrDigit", sig, art::kAccStatic, [](Runtime&, Object*, Values a) {
      const auto code_point = static_cast<uint32_t>(a[0].i());
      return Value::Int(IsLetter(code_point) || DecimalDigit(code_point) >= 0);
    });
  }
  for (auto sig : {"(CI)I", "(II)I"}) {
    cl.AddMethod(character, "digit", sig, art::kAccStatic, [](Runtime&, Object*, Values a) {
      const int digit = Digit(a[0].i());
      return Value::Int(a[1].i() < 2 || a[1].i() > 36 || digit >= a[1].i() ? -1 : digit);
    });
  }
  cl.AddMethod(character, "forDigit", "(II)C", art::kAccStatic, [](Runtime&, Object*, Values a) {
    const auto digit = a[0].i(), radix = a[1].i();
    if (radix < 2 || radix > 36 || digit < 0 || digit >= radix) return Value::Int(0);
    return Value::Int(digit < 10 ? '0' + digit : 'a' + digit - 10);
  });
  for (bool upper : {true, false}) {
    for (auto sig : {"(C)C", "(I)I"}) {
      cl.AddMethod(character, upper ? "toUpperCase" : "toLowerCase", sig, art::kAccStatic,
          [upper](Runtime&, Object*, Values a) { return Value::Int(MapCase(a[0].i(), upper)); });
    }
  }
  auto& flt = *classes['F'];
  cl.AddMethod(flt, "sum", "(FF)F", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Float(a[0].f() + a[1].f()); });
  cl.AddMethod(flt, "parseFloat", "(Ljava/lang/String;)F", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) { return Value::Float(ParseReal<float>(vm, a[0].ref())); });
  cl.AddMethod(flt, "intBitsToFloat", "(I)F", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Int(a[0].i()); });
  cl.AddMethod(flt, "floatToRawIntBits", "(F)I", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Int(a[0].i()); });
  cl.AddMethod(flt, "floatToIntBits", "(F)I", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return std::isnan(a[0].f()) ? Value::Int(0x7fc00000) : a[0]; });
  auto& dbl = *classes['D'];
  cl.AddMethod(dbl, "parseDouble", "(Ljava/lang/String;)D", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) { return Value::Double(ParseReal<double>(vm, a[0].ref())); });
  cl.AddMethod(dbl, "longBitsToDouble", "(J)D", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Long(a[0].j()); });
  cl.AddMethod(dbl, "doubleToRawLongBits", "(D)J", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return Value::Long(a[0].j()); });
  cl.AddMethod(dbl, "doubleToLongBits", "(D)J", art::kAccStatic,
      [](Runtime&, Object*, Values a) { return std::isnan(a[0].d()) ? Value::Bits(0x7ff8000000000000ull) : a[0]; });
  for (char type : std::string_view("FD")) {
    cl.AddMethod(*classes[type], "isFinite", std::string("(") + type + ")Z", art::kAccStatic,
        [type](Runtime&, Object*, Values a) {
          return Value::Int(std::isfinite(type == 'D' ? a[0].d() : a[0].f()));
        });
    for (bool nan : {false, true}) {
      const Builtin test = [type, nan](Runtime&, Object* self, Values a) {
        const Value value = self ? self->payload.Get() : a[0];
        const double real = type == 'D' ? value.d() : value.f();
        return Value::Int(nan ? std::isnan(real) : std::isinf(real));
      };
      const auto name = nan ? "isNaN" : "isInfinite";
      cl.AddMethod(*classes[type], name, "()Z", 0, test);
      cl.AddMethod(*classes[type], name, std::string("(") + type + ")Z", art::kAccStatic, test);
    }
  }
}

void InstallEnumAndReferences(Runtime& vm) {
  auto& cl = vm.linker;
  auto& enumeration = cl.Define("Ljava/lang/Enum;", kObject, art::kAccAbstract,
                                {"Ljava/lang/Comparable;", "Ljava/io/Serializable;"});
  enumeration.builtin_generic_signature = "<E:Ljava/lang/Enum<TE;>;>Ljava/lang/Object;"
                                          "Ljava/lang/Comparable<TE;>;Ljava/io/Serializable;";
  // The UI framework's JNI table registers these private methods on its boot Enum.
  const uint32_t bridge = art::kAccPrivate | art::kAccStatic | art::kAccNative;
  cl.AddMethod(enumeration, "declaringClass", "(Ljava/lang/Class;)Ljava/lang/Class;", bridge);
  cl.AddMethod(enumeration, "constant", "(Ljava/lang/Class;Ljava/lang/String;)Ljava/lang/Enum;", bridge);
  auto& ordinal = cl.AddField(enumeration, "ordinal", "I", false);
  cl.AddMethod(enumeration, "<init>", "(Ljava/lang/String;I)V", art::kAccProtected,
      [&ordinal](Runtime&, Object* self, Values a) {
        self->payload = a[0];
        self->fields[ordinal.slot] = a[1];
        return Value{};
      });
  for (auto name : {"name", "toString"}) {
    cl.AddMethod(enumeration, name, "()Ljava/lang/String;", 0,
        [](Runtime&, Object* self, Values) { return self->payload.Get(); });
  }
  cl.AddMethod(enumeration, "ordinal", "()I", 0,
      [&ordinal](Runtime&, Object* self, Values) { return self->fields[ordinal.slot]; });
  const auto declaring_type = [&enumeration](Class* type) {
    while (type && type->super != &enumeration) type = type->super;
    return type;
  };
  cl.AddMethod(enumeration, "getDeclaringClass", "()Ljava/lang/Class;", 0,
      [declaring_type](Runtime& vm, Object* self, Values) {
        return Value::Ref(vm.ClassObject(*declaring_type(self->type)));
      });
  for (auto sig : {"(Ljava/lang/Enum;)I", "(Ljava/lang/Object;)I"}) {
    cl.AddMethod(enumeration, "compareTo", sig, 0, [&ordinal, declaring_type](Runtime& vm, Object* self, Values a) {
      auto& other = vm.NonNull(a[0].ref());
      if (declaring_type(self->type) != declaring_type(other.type)) vm.Fail("Ljava/lang/ClassCastException;");
      return Value::Int(self->fields[ordinal.slot].i() - other.fields[ordinal.slot].i());
    });
  }
  cl.AddMethod(enumeration, "valueOf", "(Ljava/lang/Class;Ljava/lang/String;)Ljava/lang/Enum;", art::kAccStatic,
      [](Runtime& vm, Object*, Values a) {
        auto& type = *vm.NonNull(a[0].ref()).represented_class;
        const auto& name = vm.NonNull(a[1].ref()).text;
        Object* values = EnumConstants(vm, type).ref();
        if (values) {
          for (auto* value : values->ReferenceArray()) {
            if (value->payload.ref()->text == name) return Value::Ref(value);
          }
        }
        vm.Fail("Ljava/lang/IllegalArgumentException;", type.descriptor);
      });
  cl.AddBootNative("Ljava/lang/ref/ReferenceQueue;", "reallyPollLocked", "()Ljava/lang/ref/Reference;",
      [](Runtime&, Object* self, Values) {
        if (self->native_values.empty()) return Value{};
        const auto reference = self->native_values.front();
        self->native_values.erase(self->native_values.begin());
        reference.ref()->weak_enqueued = false;
        return reference;
      });
  auto& reference = cl.Define("Ljava/lang/ref/Reference;", kObject, art::kAccAbstract);
  reference.builtin_generic_signature = "<T:Ljava/lang/Object;>Ljava/lang/Object;";
  // Invoke pins its argument until this safepoint returns.
  cl.AddMethod(reference, "reachabilityFence", "(Ljava/lang/Object;)V", art::kAccStatic, Void);
  auto& weak = cl.Define("Ljava/lang/ref/WeakReference;", reference.descriptor);
  weak.builtin_generic_signature = "<T:Ljava/lang/Object;>Ljava/lang/ref/Reference<TT;>;";
  const Builtin init = [](Runtime&, Object* self, Values a) {
    self->SetWeakReferent(a[0].ref());
    if (a.size() > 1) self->SetWeakQueue(a[1].ref());
    return Value{};
  };
  for (auto sig : {"(Ljava/lang/Object;)V", "(Ljava/lang/Object;Ljava/lang/ref/ReferenceQueue;)V"}) {
    cl.AddMethod(reference, "<init>", sig, art::kAccProtected, init);
    cl.AddMethod(weak, "<init>", sig, 0, init);
  }
  cl.AddMethod(reference, "get", "()Ljava/lang/Object;", 0,
      [](Runtime&, Object* self, Values) { return Value::Ref(self->weak_referent); });
  cl.AddMethod(reference, "clear", "()V", 0, [](Runtime&, Object* self, Values) {
    self->weak_referent = nullptr;
    return Value{};
  });
  cl.AddMethod(reference, "refersTo", "(Ljava/lang/Object;)Z", 0,
      [](Runtime&, Object* self, Values a) { return Value::Int(self->weak_referent == a[0].ref()); });
  cl.AddMethod(reference, "enqueue", "()Z", 0,
      [](Runtime& vm, Object* self, Values) { return Value::Int(vm.EnqueueReference(*self)); });
  cl.AddMethod(reference, "isEnqueued", "()Z", 0,
      [](Runtime&, Object* self, Values) { return Value::Int(self->weak_enqueued); });
}

void InstallUnicodeScript(ClassLinker& cl) {
  constexpr auto descriptor = "Ljava/lang/Character$UnicodeScript;";
  auto& script = cl.Define(descriptor, "Ljava/lang/Enum;", art::kAccEnum | art::kAccFinal);
  script.builtin_generic_signature = "Ljava/lang/Enum<Ljava/lang/Character$UnicodeScript;>;";
  enum Script { Common, Latin, Han, Hiragana, Katakana, Hangul, Unknown };
  for (const auto* name : {"COMMON", "LATIN", "HAN", "HIRAGANA", "KATAKANA", "HANGUL", "UNKNOWN"})
    cl.AddField(script, name, descriptor, true);
  cl.AddMethod(script, "<clinit>", "()V", art::kAccStatic, [&script](Runtime& vm, Object*, Values) {
    auto& constructor = vm.linker.FindMethod(*script.super, "<init>", "(Ljava/lang/String;I)V", false);
    for (size_t i = 0; i < script.field_order.size(); ++i) {
      auto* field = script.field_order[i];
      field->value = Value::Ref(vm.NewObject(script, constructor,
          std::array{StringValue(vm, field->name), Value::Int(i)}));
    }
    return Value{};
  });
  cl.AddMethod(script, "of", "(I)Ljava/lang/Character$UnicodeScript;", art::kAccStatic,
      [&script](Runtime& vm, Object*, Values args) {
        const int cp = args[0].i();
        if (cp < 0 || cp > 0x10ffff) vm.Fail("Ljava/lang/IllegalArgumentException;", "Invalid code point");
        const auto between = [cp](int first, int last) { return first <= cp && cp <= last; };
        Script kind = Unknown;
        if (between(0x3400, 0x4dbf) || between(0x4e00, 0x9fff) || between(0xf900, 0xfaff) ||
            between(0x20000, 0x2ffff) || between(0x30000, 0x323af) || cp == 0x3005 || cp == 0x3007)
          kind = Han;
        else if (between('A', 'Z') || between('a', 'z') || between(0xc0, 0x24f))
          kind = Latin;
        else if (between(0x3041, 0x3096))
          kind = Hiragana;
        else if (between(0x30a1, 0x30fa))
          kind = Katakana;
        else if (between(0x1100, 0x11ff) || between(0xac00, 0xd7a3))
          kind = Hangul;
        else if (cp <= 0xbf)
          kind = Common;
        return script.field_order[kind]->value;
      });
  cl.AddMethod(script, "values", "()[Ljava/lang/Character$UnicodeScript;", art::kAccStatic,
      [&script](Runtime& vm, Object*, Values) {
        auto* result = vm.NewArray(vm.linker.Resolve("[Ljava/lang/Character$UnicodeScript;"),
                                   script.field_order.size());
        for (size_t i = 0; i < script.field_order.size(); ++i)
          result->SetReferenceElement(i, script.field_order[i]->value.ref());
        return Value::Ref(result);
      });
}

void InstallLocaleCategories(ClassLinker& cl) {
  constexpr auto descriptor = "Ljava/util/Locale$Category;";
  auto& category = cl.Define(descriptor, "Ljava/lang/Enum;", art::kAccEnum | art::kAccFinal);
  category.builtin_generic_signature = "Ljava/lang/Enum<Ljava/util/Locale$Category;>;";
  auto& display = cl.AddField(category, "DISPLAY", descriptor, true);
  auto& format = cl.AddField(category, "FORMAT", descriptor, true);
  cl.AddMethod(category, "<clinit>", "()V", art::kAccStatic, [&category](Runtime& vm, Object*, Values) {
    auto& ctor = vm.linker.FindMethod(*category.super, "<init>", "(Ljava/lang/String;I)V", false);
    for (size_t i = 0; i < category.field_order.size(); ++i) {
      auto& field = *category.field_order[i];
      field.value = Value::Ref(vm.NewObject(category, ctor, std::array{StringValue(vm, field.name), Value::Int(i)}));
    }
    return Value{};
  });
  cl.AddMethod(category, "values", "()[Ljava/util/Locale$Category;", art::kAccStatic,
      [&display, &format](Runtime& vm, Object*, Values) {
        auto* values = vm.NewArray(vm.linker.Resolve("[Ljava/util/Locale$Category;"), 2);
        values->SetReferenceElement(0, display.value.ref());
        values->SetReferenceElement(1, format.value.ref());
        return Value::Ref(values);
      });
  auto& locale = cl.Resolve("Ljava/util/Locale;");
  auto& base = cl.FindField(locale, "defaultLocale", locale.descriptor, true);
  auto& display_locale = cl.FindField(locale, "defaultDisplayLocale", locale.descriptor, true);
  auto& format_locale = cl.FindField(locale, "defaultFormatLocale", locale.descriptor, true);
  const auto select = [&display, &display_locale, &format_locale](Runtime& vm, Value value) -> Field& {
    return &vm.NonNull(value.ref()) == display.value.ref() ? display_locale : format_locale;
  };
  cl.AddMethod(locale, "getDefault", "(Ljava/util/Locale$Category;)Ljava/util/Locale;", art::kAccStatic,
      [select, &base](Runtime& vm, Object*, Values args) {
        const auto selected = select(vm, args[0]).value;
        return selected.ref() ? selected : base.value;
      });
  cl.AddMethod(locale, "setDefault", "(Ljava/util/Locale$Category;Ljava/util/Locale;)V", art::kAccStatic,
      [select](Runtime& vm, Object*, Values args) {
        auto& field = select(vm, args[0]);
        field.value = Value::Ref(&vm.NonNull(args[1].ref()));
        return Value{};
      });
}

}  // namespace

Value StackTraceArray(Runtime& vm, std::span<const Object::TraceFrame> trace) {
  auto& array = vm.linker.Resolve("[Ljava/lang/StackTraceElement;");
  RootScope roots(vm);
  auto* result = roots.Hold(vm.NewArray(array, trace.size()));
  if (trace.empty()) return Value::Ref(result);
  auto& element = *array.component;
  auto& ctor = vm.linker.FindMethod(element, "<init>",
      "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;I)V", false);
  for (size_t i = 0; i < trace.size(); ++i) {
    const auto [method, pc] = trace[i];
    const auto* dex = method->owner->dex;
    const char* file = dex ? dex->GetSourceFile(dex->GetClassDef(method->owner->definition)) : nullptr;
    int32_t line = method->IsNative() ? -2 : -1;
    if (dex && method->code) {
      const art::CodeItemDebugInfoAccessor debug(*dex, method->code, method->index);
      debug.DecodeDebugPositionInfo([&](const auto& position) {
        if (position.address_ > pc) return true;
        if (position.source_file_) file = position.source_file_;
        line = position.line_;
        return position.address_ == pc;
      });
    }
    RootScope entry(vm);
    const std::array args{entry.Hold(StringValue(vm, ClassName(*method->owner))),
        entry.Hold(StringValue(vm, method->name)), file ? entry.Hold(StringValue(vm, file)) : Value{},
        Value::Int(line)};
    result->SetReferenceElement(i, vm.NewObject(element, ctor, args));
  }
  return Value::Ref(result);
}

Value Runtime::UnboxProxyResult(Value result, const Method& method) {
  const auto type = method.shorty.front();
  if (type == 'V') return {};
  if (type == 'L') {
    const auto descriptor = std::string_view(method.signature).substr(method.signature.find(')') + 1);
    if (result.ref() && !linker.IsAssignable(linker.Resolve(descriptor), *result.ref()->type)) {
      Fail("Ljava/lang/ClassCastException;", descriptor);
    }
    return result;
  }
  Object& value = NonNull(result.ref());
  if (value.type->descriptor != kBoxedTypes[kBoxedPrimitives.find(type)]) {
    Fail("Ljava/lang/ClassCastException;", value.type->descriptor);
  }
  return value.payload.Get();
}

Value Runtime::BoxReflectionResult(Value value, char type) {
  if (type == 'V') return {};
  if (type == 'L') return value;
  return BoxReflectivePrimitive(*this, value, type);
}

void Runtime::InstallBootClasses() {
  InstallObject(*this);
  InstallThrowable(*this);
  InstallStrings(*this);
  linker.AddBootNative("Lorg/json/JSONTokener;", "findQuoteOrEscape", "(Ljava/lang/String;IC)I",
      [](Runtime& vm, Object*, Values args) {
        const auto& text = vm.NonNull(args[0].ref()).text;
        const auto start = static_cast<size_t>(args[1].i());
        if (start > text.size()) vm.Fail("Ljava/lang/StringIndexOutOfBoundsException;");
        const auto quote = static_cast<char16_t>(args[2].i());
        return Value::Int(static_cast<int32_t>(ScanJsonString<false>(text, start, quote)));
      });
  linker.AddBootNative("Lorg/json/JSONStringer;", "findEscape", "(Ljava/lang/String;I)I",
      [](Runtime& vm, Object*, Values args) {
        const auto& text = vm.NonNull(args[0].ref()).text;
        const auto start = static_cast<size_t>(args[1].i());
        if (start > text.size()) vm.Fail("Ljava/lang/StringIndexOutOfBoundsException;");
        return Value::Int(static_cast<int32_t>(ScanJsonString<true>(text, start, u'"')));
      });
  InstallRegex(*this);
  InstallMessageDigest(*this);
  InstallChecksum(*this);
  InstallNumbers(*this);
  InstallEnumAndReferences(*this);
  InstallLocaleCategories(linker);
  InstallUnicodeScript(linker);
  InstallCollections(*this);
  InstallPlatform(*this);
  auto& reflect_array = linker.Resolve("Ljava/lang/reflect/Array;");
  linker.AddMethod(reflect_array, "get", "(Ljava/lang/Object;I)Ljava/lang/Object;", art::kAccStatic,
      [](Runtime& vm, Object*, Values args) {
        const auto& array = vm.NonNull(args[0].ref());
        const auto* component = array.type->component;
        if (!component) vm.Fail("Ljava/lang/IllegalArgumentException;", "Argument is not an array");
        const auto value = vm.ArrayElement(array, args[1].i());
        return component->IsPrimitive() ? BoxReflectivePrimitive(vm, value, component->kind) : value;
      });
  linker.AddMethod(reflect_array, "set", "(Ljava/lang/Object;ILjava/lang/Object;)V", art::kAccStatic,
      [](Runtime& vm, Object*, Values args) {
        auto& array = vm.NonNull(args[0].ref());
        auto* component = array.type->component;
        if (!component) vm.Fail("Ljava/lang/IllegalArgumentException;", "Argument is not an array");
        vm.StoreArrayElement(array, args[1].i(), ReflectArgument(vm, args[2], *component));
        return Value{};
      });
}

}  // namespace wa::interp
