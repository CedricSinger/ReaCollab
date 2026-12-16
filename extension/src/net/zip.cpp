#include "net/zip.h"

#include <algorithm>
#include <cstring>
#include <filesystem>

#include <zlib.h>

#include "net/fs_util.h"

namespace reacollab::net::zip {

namespace fs = std::filesystem;

namespace {

constexpr uint32_t kLocalSig = 0x04034b50;
constexpr uint32_t kCentralSig = 0x02014b50;
constexpr uint32_t kEndSig = 0x06054b50;
constexpr uint16_t kUtf8Flag = 0x0800;
constexpr uint16_t kMadeByUnix = (3 << 8) | 30;
constexpr uint16_t kDosDate = ((2020 - 1980) << 9) | (1 << 5) | 1;  // fixed: 2020-01-01
constexpr uint32_t kIfDir = 0040000, kIfReg = 0100000, kIfLnk = 0120000, kIfMt = 0170000;
constexpr size_t kBuf = 256 * 1024;

void Put16(std::string& s, uint16_t v) {
  s += char(v & 0xFF);
  s += char(v >> 8);
}
void Put32(std::string& s, uint32_t v) {
  for (int k = 0; k < 4; ++k) s += char((v >> (8 * k)) & 0xFF);
}
uint16_t Get16(const char* p) { return uint16_t(uint8_t(p[0]) | uint8_t(p[1]) << 8); }
uint32_t Get32(const char* p) {
  return uint32_t(uint8_t(p[0])) | uint32_t(uint8_t(p[1])) << 8 | uint32_t(uint8_t(p[2])) << 16 |
         uint32_t(uint8_t(p[3])) << 24;
}

}  // namespace

bool SafeEntryName(const std::string& name) {
  if (name.empty() || name.size() > 4096 || name[0] == '/') return false;
  for (char c : name)
    if (static_cast<unsigned char>(c) < 0x20 || c == '\\' || c == ':') return false;
  std::string_view rest = name;
  if (rest.back() == '/') rest.remove_suffix(1);
  size_t pos = 0;
  while (pos <= rest.size()) {
    size_t e = rest.find('/', pos);
    if (e == std::string_view::npos) e = rest.size();
    const std::string_view part = rest.substr(pos, e - pos);
    if (part.empty() || part == "." || part == "..") return false;
    pos = e + 1;
  }
  return true;
}

bool Entry::IsDir() const { return (!name.empty() && name.back() == '/') || (mode & kIfMt) == kIfDir; }
bool Entry::IsSymlink() const { return (mode & kIfMt) == kIfLnk; }

// ---------------------------------------------------------------------------
// Writer
// ---------------------------------------------------------------------------

bool Writer::Fail(std::string why) {
  if (error_.empty()) error_ = std::move(why);
  return false;
}

bool Writer::Open(const std::string& path) {
  out_.open(P(path), std::ios::binary | std::ios::trunc);
  if (!out_) return Fail("cannot write " + path);
  return true;
}

bool Writer::WriteEntry(const std::string& name, uint32_t external, bool deflate, std::istream* in,
                        const std::string* data) {
  if (!error_.empty()) return false;
  if (!SafeEntryName(name)) return Fail("bad entry name " + name);
  const auto start = out_.tellp();
  if (start < 0 || uint64_t(start) > kMaxArchive) return Fail("the package is larger than 4 GB");
  Central c;
  c.name = name;
  c.method = deflate ? 8 : 0;
  c.external = external;
  c.offset = uint32_t(start);

  std::string h;
  Put32(h, kLocalSig);
  Put16(h, 20);
  Put16(h, kUtf8Flag);
  Put16(h, c.method);
  Put16(h, 0);
  Put16(h, kDosDate);
  Put32(h, 0);  // crc, sizes: written after the data
  Put32(h, 0);
  Put32(h, 0);
  Put16(h, uint16_t(name.size()));
  Put16(h, 0);
  h += name;
  out_.write(h.data(), std::streamsize(h.size()));

  uLong crc = crc32(0, nullptr, 0);
  uint64_t usize = 0, csize = 0;
  std::vector<char> inBuf(kBuf), outBuf(kBuf);
  z_stream z{};
  if (deflate && deflateInit2(&z, 6, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK)
    return Fail("deflate failed");
  size_t dataPos = 0;
  for (bool last = false; !last;) {
    size_t n = 0;
    if (in) {
      in->read(inBuf.data(), std::streamsize(inBuf.size()));
      n = size_t(std::max<std::streamsize>(in->gcount(), 0));
      if (in->bad()) {
        if (deflate) deflateEnd(&z);
        return Fail("cannot read a file for " + name);
      }
      last = n < inBuf.size();
    } else if (data) {
      n = std::min(kBuf, data->size() - dataPos);
      std::memcpy(inBuf.data(), data->data() + dataPos, n);
      dataPos += n;
      last = dataPos >= data->size();
    } else {
      last = true;
    }
    crc = crc32(crc, reinterpret_cast<const Bytef*>(inBuf.data()), uInt(n));
    usize += n;
    content_ += n;
    if (!deflate) {
      out_.write(inBuf.data(), std::streamsize(n));
      csize += n;
      continue;
    }
    z.next_in = reinterpret_cast<Bytef*>(inBuf.data());
    z.avail_in = uInt(n);
    do {
      z.next_out = reinterpret_cast<Bytef*>(outBuf.data());
      z.avail_out = uInt(outBuf.size());
      const int r = ::deflate(&z, last ? Z_FINISH : Z_NO_FLUSH);
      if (r == Z_STREAM_ERROR) {
        deflateEnd(&z);
        return Fail("deflate failed");
      }
      const size_t produced = outBuf.size() - z.avail_out;
      out_.write(outBuf.data(), std::streamsize(produced));
      csize += produced;
    } while (z.avail_out == 0);
  }
  if (deflate) deflateEnd(&z);
  if (usize > kMaxArchive || csize > kMaxArchive) return Fail(name + " is larger than 4 GB");
  c.crc = uint32_t(crc);
  c.usize = uint32_t(usize);
  c.csize = uint32_t(csize);

  const auto end = out_.tellp();
  std::string sizes;
  Put32(sizes, c.crc);
  Put32(sizes, c.csize);
  Put32(sizes, c.usize);
  out_.seekp(start + std::streamoff(14));
  out_.write(sizes.data(), std::streamsize(sizes.size()));
  out_.seekp(end);
  if (!out_) return Fail("cannot write the package");
  entries_.push_back(std::move(c));
  return true;
}

bool Writer::AddFile(const std::string& name, const std::string& srcPath, uint32_t mode) {
  std::ifstream in(P(srcPath), std::ios::binary);
  if (!in) return Fail("cannot read " + srcPath);
  return WriteEntry(name, (kIfReg | (mode & 07777)) << 16, true, &in, nullptr);
}

bool Writer::AddData(const std::string& name, const std::string& data, uint32_t mode) {
  return WriteEntry(name, (kIfReg | (mode & 07777)) << 16, true, nullptr, &data);
}

bool Writer::AddDir(const std::string& name, uint32_t mode) {
  const std::string n = name.empty() || name.back() == '/' ? name : name + "/";
  return WriteEntry(n, ((kIfDir | (mode & 07777)) << 16) | 0x10, false, nullptr, nullptr);
}

bool Writer::AddSymlink(const std::string& name, const std::string& target) {
  return WriteEntry(name, (kIfLnk | 0777) << 16, false, nullptr, &target);
}

bool Writer::AddTree(const std::string& srcPath, const std::string& name, uint64_t limit) {
  std::error_code ec;
  const fs::path src = P(srcPath);
  const auto st = fs::symlink_status(src, ec);
  if (ec) return Fail("cannot read " + srcPath);
  if (fs::is_symlink(st)) {
    const auto target = fs::read_symlink(src, ec);
    if (ec) return Fail("cannot read the link " + srcPath);
    return AddSymlink(name, Generic(target));
  }
  if (fs::is_directory(st)) {
    if (!AddDir(name + "/", uint32_t(st.permissions()) & 0777)) return false;
    std::vector<fs::path> children;
    for (const auto& e : fs::directory_iterator(src, ec)) children.push_back(e.path());
    if (ec) return Fail("cannot list " + srcPath);
    std::sort(children.begin(), children.end());
    for (const auto& c : children)
      if (!AddTree(U8(c), name + "/" + U8(c.filename()), limit)) return false;
    return true;
  }
  if (!fs::is_regular_file(st)) return true;  // sockets, devices: skip
  const uint64_t size = fs::file_size(src, ec);
  if (!ec && content_ + size > limit) return Fail("the plugin is larger than the size limit");
  uint32_t mode = uint32_t(st.permissions()) & 0777;
  if (mode == 0) mode = 0644;
  return AddFile(name, srcPath, mode);
}

bool Writer::Close() {
  if (!error_.empty()) {
    out_.close();
    return false;
  }
  const auto cdStart = out_.tellp();
  std::string cd;
  for (const auto& c : entries_) {
    Put32(cd, kCentralSig);
    Put16(cd, kMadeByUnix);
    Put16(cd, 20);
    Put16(cd, kUtf8Flag);
    Put16(cd, c.method);
    Put16(cd, 0);
    Put16(cd, kDosDate);
    Put32(cd, c.crc);
    Put32(cd, c.csize);
    Put32(cd, c.usize);
    Put16(cd, uint16_t(c.name.size()));
    Put16(cd, 0);
    Put16(cd, 0);
    Put16(cd, 0);
    Put16(cd, 0);
    Put32(cd, c.external);
    Put32(cd, c.offset);
    cd += c.name;
  }
  if (entries_.size() > 0xFFFF) return Fail("too many files in the package");
  if (uint64_t(cdStart) + cd.size() > kMaxArchive) return Fail("the package is larger than 4 GB");
  const uint32_t cdSize = uint32_t(cd.size());
  Put32(cd, kEndSig);
  Put16(cd, 0);
  Put16(cd, 0);
  Put16(cd, uint16_t(entries_.size()));
  Put16(cd, uint16_t(entries_.size()));
  Put32(cd, cdSize);
  Put32(cd, uint32_t(cdStart));
  Put16(cd, 0);
  out_.write(cd.data(), std::streamsize(cd.size()));
  out_.close();
  if (!out_) return Fail("cannot write the package");
  return true;
}

// ---------------------------------------------------------------------------
// Reader
// ---------------------------------------------------------------------------

bool Reader::Fail(std::string why) {
  if (error_.empty()) error_ = std::move(why);
  return false;
}

bool Reader::Open(const std::string& path) {
  in_.open(P(path), std::ios::binary);
  if (!in_) return Fail("cannot read " + path);
  in_.seekg(0, std::ios::end);
  fileSize_ = uint64_t(in_.tellg());
  const uint64_t tail = std::min<uint64_t>(fileSize_, 65535 + 22);
  std::string buf(size_t(tail), '\0');
  in_.seekg(std::streamoff(fileSize_ - tail));
  in_.read(buf.data(), std::streamsize(tail));
  if (!in_) return Fail("not a package (cannot read its end)");
  size_t eocd = std::string::npos;
  for (size_t i = buf.size() >= 22 ? buf.size() - 22 : 0;; --i) {
    if (Get32(&buf[i]) == kEndSig) {
      eocd = i;
      break;
    }
    if (i == 0) break;
  }
  if (eocd == std::string::npos || buf.size() < 22) return Fail("not a package (no ZIP directory)");
  const uint16_t count = Get16(&buf[eocd + 10]);
  const uint32_t cdSize = Get32(&buf[eocd + 12]);
  const uint32_t cdOffset = Get32(&buf[eocd + 16]);
  if (uint64_t(cdOffset) + cdSize > fileSize_) return Fail("damaged package (directory)");
  std::string cd(cdSize, '\0');
  in_.seekg(std::streamoff(cdOffset));
  in_.read(cd.data(), std::streamsize(cdSize));
  if (!in_) return Fail("damaged package (directory)");
  size_t p = 0;
  for (uint16_t i = 0; i < count; ++i) {
    if (p + 46 > cd.size() || Get32(&cd[p]) != kCentralSig) return Fail("damaged package (entry)");
    Entry e;
    const uint16_t madeBy = Get16(&cd[p + 4]);
    const uint16_t flags = Get16(&cd[p + 8]);
    e.method = Get16(&cd[p + 10]);
    e.crc = Get32(&cd[p + 16]);
    e.csize = Get32(&cd[p + 20]);
    e.usize = Get32(&cd[p + 24]);
    const uint16_t nameLen = Get16(&cd[p + 28]), extraLen = Get16(&cd[p + 30]), commentLen = Get16(&cd[p + 32]);
    const uint32_t external = Get32(&cd[p + 38]);
    e.offset = Get32(&cd[p + 42]);
    if (p + 46 + nameLen + extraLen + commentLen > cd.size()) return Fail("damaged package (entry)");
    e.name = cd.substr(p + 46, nameLen);
    if ((madeBy >> 8) == 3) e.mode = external >> 16;
    if (flags & 1) return Fail("encrypted packages are not supported");
    if (e.method != 0 && e.method != 8) return Fail("unsupported compression in " + e.name);
    p += 46 + nameLen + extraLen + commentLen;
    entries_.push_back(std::move(e));
  }
  return true;
}

template <typename Sink>
bool Reader::Inflate(const Entry& e, Sink sink) {
  char lh[30];
  in_.clear();
  in_.seekg(std::streamoff(e.offset));
  in_.read(lh, 30);
  if (!in_ || Get32(lh) != kLocalSig) return Fail("damaged package (" + e.name + ")");
  const uint64_t dataStart = e.offset + 30 + Get16(lh + 26) + Get16(lh + 28);
  if (dataStart + e.csize > fileSize_) return Fail("damaged package (" + e.name + ")");
  in_.seekg(std::streamoff(dataStart));
  std::vector<char> inBuf(kBuf), outBuf(kBuf);
  uLong crc = crc32(0, nullptr, 0);
  uint64_t left = e.csize, produced = 0;
  if (e.method == 0) {
    while (left > 0) {
      const size_t n = size_t(std::min<uint64_t>(left, inBuf.size()));
      in_.read(inBuf.data(), std::streamsize(n));
      if (!in_) return Fail("damaged package (" + e.name + ")");
      crc = crc32(crc, reinterpret_cast<const Bytef*>(inBuf.data()), uInt(n));
      if (!sink(inBuf.data(), n)) return false;
      produced += n;
      left -= n;
    }
  } else {
    z_stream z{};
    if (inflateInit2(&z, -MAX_WBITS) != Z_OK) return Fail("inflate failed");
    int r = Z_OK;
    while (r != Z_STREAM_END) {
      if (z.avail_in == 0) {
        if (left == 0) break;
        const size_t n = size_t(std::min<uint64_t>(left, inBuf.size()));
        in_.read(inBuf.data(), std::streamsize(n));
        if (!in_) {
          inflateEnd(&z);
          return Fail("damaged package (" + e.name + ")");
        }
        left -= n;
        z.next_in = reinterpret_cast<Bytef*>(inBuf.data());
        z.avail_in = uInt(n);
      }
      z.next_out = reinterpret_cast<Bytef*>(outBuf.data());
      z.avail_out = uInt(outBuf.size());
      r = ::inflate(&z, Z_NO_FLUSH);
      if (r != Z_OK && r != Z_STREAM_END) {
        inflateEnd(&z);
        return Fail("damaged package (" + e.name + ")");
      }
      const size_t n = outBuf.size() - z.avail_out;
      produced += n;
      if (produced > e.usize) {
        inflateEnd(&z);
        return Fail("damaged package (" + e.name + " is larger than stated)");
      }
      crc = crc32(crc, reinterpret_cast<const Bytef*>(outBuf.data()), uInt(n));
      if (n && !sink(outBuf.data(), n)) {
        inflateEnd(&z);
        return false;
      }
    }
    inflateEnd(&z);
    if (r != Z_STREAM_END) return Fail("damaged package (" + e.name + ")");
  }
  if (produced != e.usize || uint32_t(crc) != e.crc) return Fail("damaged package (" + e.name + ": checksum)");
  return true;
}

bool Reader::ReadData(const Entry& e, std::string& out, uint64_t limit) {
  out.clear();
  if (e.usize > limit) return Fail(e.name + " is too large");
  return Inflate(e, [&](const char* d, size_t n) {
    out.append(d, n);
    return true;
  });
}

bool Reader::ExtractFile(const Entry& e, const std::string& dest) {
  std::ofstream out(P(dest), std::ios::binary | std::ios::trunc);
  if (!out) return Fail("cannot write " + dest);
  const bool ok = Inflate(e, [&](const char* d, size_t n) {
    out.write(d, std::streamsize(n));
    if (!out) return Fail("cannot write " + dest);
    return true;
  });
  out.close();
  return ok && (out.good() || Fail("cannot write " + dest));
}

}  // namespace reacollab::net::zip
