#include "boot.h"

#include <algorithm>
#include <span>
#include <zlib.h>

namespace wa::interp {

struct ZlibStream {
  z_stream stream{};
  bool decompress = false;

  ~ZlibStream() {
    if (!stream.state) return;
    if (decompress) inflateEnd(&stream);
    else deflateEnd(&stream);
  }
};

namespace {

constexpr int32_t kChunk = 64 * 1024;

z_stream& Stream(Runtime& vm, Object* owner) {
  const auto it = vm.zlib_streams.find(owner);
  if (it == vm.zlib_streams.end()) {
    vm.Fail("Ljava/lang/NullPointerException;", "Compression stream has been closed");
  }
  return it->second->stream;
}

void CheckRange(Runtime& vm, const Object& array, int32_t offset, int32_t length) {
  if (offset < 0 || length < 0 || uint64_t(offset) + length > vm.ArrayLength(array)) {
    vm.Fail("Ljava/lang/ArrayIndexOutOfBoundsException;");
  }
}

void ReadBytes(Runtime& vm, const Object& array, size_t offset, std::span<uint8_t> bytes) {
  if (bytes.empty()) return;
  if (const auto* memory = vm.DirectArray(array)) {
    if (!memory->Read(offset, bytes)) vm.Fail("Ljava/lang/IllegalStateException;", "Array backing memory");
    return;
  }
  for (size_t index = 0; index < bytes.size(); ++index) {
    bytes[index] = static_cast<uint8_t>(array.elements[offset + index].i());
  }
}

void WriteBytes(Runtime& vm, Object& array, size_t offset, std::span<const uint8_t> bytes) {
  if (bytes.empty()) return;
  if (auto* memory = vm.DirectArray(array)) {
    if (!memory->Write(offset, bytes)) vm.Fail("Ljava/lang/IllegalStateException;", "Array backing memory");
    return;
  }
  for (size_t index = 0; index < bytes.size(); ++index) {
    array.elements[offset + index] = Value::Int(static_cast<int8_t>(bytes[index]));
  }
}

void CheckZlib(Runtime& vm, int status) {
  if (status == Z_MEM_ERROR) vm.Fail("Ljava/lang/OutOfMemoryError;", "Compression stream");
  if (status != Z_OK) vm.Fail("Ljava/lang/IllegalStateException;", "Invalid compression stream state");
}

Value Transfer(Runtime& vm, Object* owner, Values args, bool decompress) {
  auto& stream = Stream(vm, owner);
  const auto& source = vm.NonNull(args[0].ref());
  auto& destination = vm.NonNull(args[3].ref());
  const auto input_offset = args[1].i(), input_length = args[2].i();
  const auto output_offset = args[4].i(), output_length = args[5].i();
  CheckRange(vm, source, input_offset, input_length);
  CheckRange(vm, destination, output_offset, output_length);

  const auto available_input = std::min(input_length, kChunk);
  const auto available_output = std::min(output_length, kChunk);
  std::vector<uint8_t> input(available_input), output(std::max(available_output, 1));
  ReadBytes(vm, source, input_offset, input);
  stream.next_in = input.data();
  stream.avail_in = available_input;
  stream.next_out = output.data();
  stream.avail_out = available_output;

  const auto params = decompress ? 0 : args[7].i();
  int status;
  if (decompress) {
    status = inflate(&stream, Z_NO_FLUSH);
  } else if (params != 0) {
    status = deflateParams(&stream, params >> 3, (params >> 1) & 3);
  } else {
    status = deflate(&stream, available_input == input_length ? args[6].i() : Z_NO_FLUSH);
  }
  const uint64_t read = available_input - stream.avail_in;
  const uint64_t written = available_output - stream.avail_out;
  stream.next_in = stream.next_out = nullptr;
  stream.avail_in = stream.avail_out = 0;
  WriteBytes(vm, destination, output_offset, std::span(output).first(written));
  if (status == Z_DATA_ERROR && decompress) {
    const auto set = [&](const char* field, uint64_t count) {
      owner->fields[vm.linker.FindField(*owner->type, field, "I", false).slot] = Value::Int(count);
    };
    set("inputConsumed", read);
    set("outputConsumed", written);
    vm.Fail("Ljava/util/zip/DataFormatException;", stream.msg ? stream.msg : "Invalid compressed data");
  }
  if (status != Z_BUF_ERROR && status != Z_STREAM_END && status != Z_NEED_DICT) CheckZlib(vm, status);
  const bool needs_attention = decompress ? status == Z_NEED_DICT : params != 0 && status == Z_BUF_ERROR;
  return Value::Bits(read | (written << 31) | (uint64_t(status == Z_STREAM_END) << 62) |
                     (uint64_t(needs_attention) << 63));
}

}  // namespace

void InstallZlibStreams(Runtime& vm) {
  constexpr auto kDeflater = "Ljava/util/zip/Deflater;";
  constexpr auto kInflater = "Ljava/util/zip/Inflater;";
  auto& linker = vm.linker;
  linker.AddBootNative(kDeflater, "init", "(IIZ)V", [](Runtime& vm, Object* owner, Values args) {
    const auto state = std::make_shared<ZlibStream>();
    const auto status = deflateInit2(&state->stream, args[0].i(), Z_DEFLATED,
        args[2].i() ? -MAX_WBITS : MAX_WBITS, 8, args[1].i());
    if (status == Z_STREAM_ERROR) vm.Fail("Ljava/lang/IllegalArgumentException;", "Invalid deflater parameters");
    CheckZlib(vm, status);
    vm.zlib_streams.insert_or_assign(owner, state);
    return Value{};
  });
  linker.AddBootNative(kInflater, "init", "(Z)V", [](Runtime& vm, Object* owner, Values args) {
    const auto state = std::make_shared<ZlibStream>();
    state->decompress = true;
    CheckZlib(vm, inflateInit2(&state->stream, args[0].i() ? -MAX_WBITS : MAX_WBITS));
    vm.zlib_streams.insert_or_assign(owner, state);
    return Value{};
  });
  linker.AddBootNative(kDeflater, "deflateBytesBytes", "([BII[BIIII)J", [](Runtime& vm, Object* owner, Values args) {
    return Transfer(vm, owner, args, false);
  });
  linker.AddBootNative(kInflater, "inflateBytesBytes", "([BII[BII)J", [](Runtime& vm, Object* owner, Values args) {
    return Transfer(vm, owner, args, true);
  });
  for (const auto type : {kDeflater, kInflater}) {
    const bool decompress = type == std::string_view(kInflater);
    linker.AddBootNative(type, "setDictionaryBytes", "([BII)V",
        [decompress](Runtime& vm, Object* owner, Values args) {
          auto& stream = Stream(vm, owner);
          const auto& array = vm.NonNull(args[0].ref());
          const auto offset = args[1].i(), length = args[2].i();
          CheckRange(vm, array, offset, length);
          std::vector<uint8_t> dictionary(std::max(1, length));
          ReadBytes(vm, array, offset, std::span(dictionary).first(length));
          const auto status = decompress ? inflateSetDictionary(&stream, dictionary.data(), length)
                                        : deflateSetDictionary(&stream, dictionary.data(), length);
          if (status != Z_OK) vm.Fail("Ljava/lang/IllegalArgumentException;", "Invalid compression dictionary");
          return Value{};
        });
    linker.AddBootNative(type, "adler", "()I", [](Runtime& vm, Object* owner, Values) {
      return Value::Int(Stream(vm, owner).adler);
    });
    linker.AddBootNative(type, "resetStream", "()V", [decompress](Runtime& vm, Object* owner, Values) {
      auto& stream = Stream(vm, owner);
      CheckZlib(vm, decompress ? inflateReset(&stream) : deflateReset(&stream));
      return Value{};
    });
    linker.AddBootNative(type, "closeStream", "()V", [](Runtime& vm, Object* owner, Values) {
      vm.zlib_streams.erase(owner);
      return Value{};
    });
  }
}

}  // namespace wa::interp
