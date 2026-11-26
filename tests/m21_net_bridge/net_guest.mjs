export function loadGuest(module, elf) {
  const pointer = module._malloc(elf.length);
  if (!pointer) throw new Error('Could not allocate the ARM64 fixture');
  module.HEAPU8.set(elf, pointer);
  const status = module._wa_m21_net_load(pointer, elf.length);
  if (status) {
    module._free(pointer);
    throw new Error(`ARM64 fixture load failed (${status})`);
  }
  return () => {
    module._wa_m21_net_destroy();
    module._free(pointer);
  };
}

export function runHttpGuest(module, { httpPort, unusedPort }) {
  const start = performance.now();
  const result = module._wa_m21_net_http(httpPort, unusedPort);
  if (result) throw new Error(`ARM64 HTTP fixture failed at guest_net.c:${result}`);
  return performance.now() - start;
}

export function runDnsGuest(module, host) {
  if (!host) return {};
  const name = new TextEncoder().encode(`${host}\0`);
  const pointer = module._malloc(name.length + 4);
  if (!pointer) throw new Error('Could not allocate the guest DNS buffer');
  try {
    module.HEAPU8.set(name, pointer);
    const address = pointer + name.length;
    const status = module._wa_m21_net_dns(pointer, name.length, address);
    if (status) throw new Error(`Guest getaddrinfo(${host}) failed (${status})`);
    return { dnsHost: host, dnsAddress: module.HEAPU8.subarray(address, address + 4).join('.') };
  } finally {
    module._free(pointer);
  }
}

const retryIo = () => new Promise(resolve => setTimeout(resolve, 2));

export function openGuestStream(module, port) {
  const fd = module._wa_m21_net_open(port);
  if (fd < 0) throw new Error(`Blocking IPv6-mapped connect failed (${fd})`);
  const size = 64 * 1024;
  const pointer = module._malloc(size);
  if (!pointer) {
    module._wa_m21_net_close(fd);
    throw new Error('Could not allocate the guest socket buffer');
  }
  let closed = false;
  return {
    async read() {
      while (!closed) {
        const count = module._wa_m21_net_recv(fd, pointer, size);
        if (count === -11) {
          await retryIo();
          continue;
        }
        if (count < 0) throw new Error(`Guest recv failed (${count})`);
        return count ? module.HEAPU8.slice(pointer, pointer + count) : null;
      }
      return null;
    },
    async write(bytes) {
      let offset = 0;
      while (offset < bytes.length) {
        if (closed) throw new Error('Guest socket was closed during write');
        const chunk = bytes.subarray(offset, offset + size);
        module.HEAPU8.set(chunk, pointer);
        const count = module._wa_m21_net_send(fd, pointer, chunk.length);
        if (count === -11) {
          await retryIo();
          continue;
        }
        if (count <= 0) throw new Error(`Guest send failed (${count})`);
        offset += count;
      }
    },
    close() {
      if (closed) return;
      closed = true;
      const status = module._wa_m21_net_close(fd);
      module._free(pointer);
      if (status) throw new Error(`Guest close failed (${status})`);
    },
  };
}
