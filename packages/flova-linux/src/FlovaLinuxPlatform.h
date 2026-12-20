#pragma once

// Private POSIX/TLS transport shared by the Linux facade and its host tests.
#include <FlovaArduinoPlatform.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <new>

namespace flova_linux {
namespace detail {

inline int bioSocketWrite(BIO* bio, const char* data, int length) {
  if (!data || length <= 0) return 0;
  const int fd = static_cast<int>(reinterpret_cast<intptr_t>(BIO_get_data(bio)));
  BIO_clear_retry_flags(bio);
  const ssize_t result = send(fd, data, static_cast<size_t>(length), MSG_NOSIGNAL);
  if (result < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
    BIO_set_retry_write(bio);
    return -1;
  }
  return static_cast<int>(result);
}

inline int bioSocketRead(BIO* bio, char* data, int length) {
  if (!data || length <= 0) return 0;
  const int fd = static_cast<int>(reinterpret_cast<intptr_t>(BIO_get_data(bio)));
  BIO_clear_retry_flags(bio);
  const ssize_t result = recv(fd, data, static_cast<size_t>(length), 0);
  if (result < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
    BIO_set_retry_read(bio);
    return -1;
  }
  return static_cast<int>(result);
}

inline long bioSocketCtrl(BIO*, int cmd, long, void*) {
  return cmd == BIO_CTRL_FLUSH ? 1 : 0;
}

inline BIO_METHOD* noSigpipeBioMethod() {
  static BIO_METHOD* method = []() -> BIO_METHOD* {
    BIO_METHOD* created = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK,
                                       "flova_nosigpipe_sock");
    if (!created) return nullptr;
    BIO_meth_set_write(created, bioSocketWrite);
    BIO_meth_set_read(created, bioSocketRead);
    BIO_meth_set_ctrl(created, bioSocketCtrl);
    return created;
  }();
  return method;
}

class LinuxPlatform final : public FlovaArduinoPlatform {
 public:
  LinuxPlatform() = default;
  LinuxPlatform(const LinuxPlatform&) = delete;
  LinuxPlatform& operator=(const LinuxPlatform&) = delete;
  ~LinuxPlatform() override {
    closeLinkInternal(true);
    if (ctx_) {
      SSL_CTX_free(ctx_);
      ctx_ = nullptr;
    }
  }

  bool connected() override { return tlsReady_; }
  int available() override {
    // Drain the final record before checking for TLS close_notify. A read on
    // every byte could discard a complete buffered frame on peer shutdown.
    if (rxHead_ == rxTail_) {
      rxHead_ = rxTail_ = 0;
      fillRx();
    }
    return static_cast<int>((rxTail_ + sizeof(rx_) - rxHead_) % sizeof(rx_));
  }
  int read() override { return readByte(); }
  int read(uint8_t* dst, size_t maxLen) override {
    if (!dst || !maxLen) return 0;
    const int avail = available();
    if (avail <= 0) return 0;
    size_t count = static_cast<size_t>(avail);
    if (count > maxLen) count = maxLen;
    const size_t first = sizeof(rx_) - rxHead_;
    if (count <= first) {
      memcpy(dst, rx_ + rxHead_, count);
    } else {
      memcpy(dst, rx_ + rxHead_, first);
      memcpy(dst + first, rx_, count - first);
    }
    rxHead_ = (rxHead_ + count) % sizeof(rx_);
    if (rxHead_ == rxTail_) rxHead_ = rxTail_ = 0;
    return static_cast<int>(count);
  }
  bool linkClosed() const override { return socket_ < 0; }
  const char* linkError() const override { return linkError_; }
  bool beginLink() override { return true; }

  bool startLink(const char* host, uint16_t port) override {
    closeLinkInternal(true);
    if (!host || !*host || !port || strnlen(host, sizeof(Resolver::host)) == sizeof(Resolver::host)) {
      linkError_ = "link_open_failed";
      return false;
    }
    // Keep one worker slot across disconnects. A stalled system lookup cannot
    // block the caller or accumulate more workers on reconnect.
    if (resolver_ && !resolver_->done.load()) return false;
    if (!resolver_) resolver_.reset(new (std::nothrow) Resolver);
    if (!resolver_) {
      linkError_ = "link_open_failed";
      return false;
    }
    const std::shared_ptr<Resolver> result = resolver_;
    // The previous worker's final access publishes done. Reuse its bounded
    // slot only after that handoff, even if closeLink cancelled the attempt.
    result->done.store(false);
    result->failed = false;
    result->addressCount = 0;
    result->port = port;
    memcpy(result->host, host, strlen(host) + 1);
    addressIndex_ = 0;
    linkError_ = "link_open_failed";
    resolverActive_ = true;

    std::shared_ptr<Resolver>* taskArg = new (std::nothrow) std::shared_ptr<Resolver>(result);
    if (!taskArg) {
      resolverActive_ = false;
      result->done.store(true);
      linkError_ = "link_open_failed";
      return false;
    }
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
      delete taskArg;
      resolverActive_ = false;
      result->done.store(true);
      return false;
    }
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    const int created = pthread_create(&thread, &attr, resolveWorker, taskArg);
    pthread_attr_destroy(&attr);
    if (created != 0) {
      delete taskArg;
      resolverActive_ = false;
      result->done.store(true);
      return false;
    }
    return true;
  }

  FlovaLinkOpenStatus pollLink() override {
    if (tlsReady_) return FlovaLinkOpenStatus::Connected;
    if (!resolverActive_) return FlovaLinkOpenStatus::Failed;
    if (!resolver_->done.load()) return FlovaLinkOpenStatus::InProgress;
    if (resolver_->failed || !resolver_->addressCount) {
      linkError_ = "link_dns_failed";
      return FlovaLinkOpenStatus::Failed;
    }
    while (socket_ < 0 && addressIndex_ < resolver_->addressCount) {
      const AddressEntry& entry = resolver_->addresses[addressIndex_];
      socket_ = socket(entry.family, entry.type | SOCK_NONBLOCK | SOCK_CLOEXEC, entry.protocol);
      if (socket_ < 0) {
        ++addressIndex_;
        continue;
      }
      const int result = connect(socket_,
                                 reinterpret_cast<const struct sockaddr*>(&entry.address),
                                 entry.length);
      if (result != 0 && errno != EINPROGRESS && errno != EINTR) {
        close(socket_);
        socket_ = -1;
        ++addressIndex_;
        continue;
      }
      connecting_ = result != 0;
    }
    if (socket_ < 0) {
      linkError_ = "link_tcp_failed";
      return FlovaLinkOpenStatus::Failed;
    }
    if (connecting_) {
      pollfd event = {socket_, POLLOUT, 0};
      const int ready = poll(&event, 1, 0);
      if (!ready || (ready < 0 && errno == EINTR)) return FlovaLinkOpenStatus::InProgress;
      if (ready < 0) {
        return advanceOrFailTcp();
      }
      int error = 0;
      socklen_t length = sizeof(error);
      if (getsockopt(socket_, SOL_SOCKET, SO_ERROR, &error, &length) != 0) {
        return advanceOrFailTcp();
      }
      if (error == EINPROGRESS || error == EALREADY) return FlovaLinkOpenStatus::InProgress;
      if (error != 0) {
        return advanceOrFailTcp();
      }
      connecting_ = false;
    }
    if (!ssl_) {
      if (!ctx_) {
        SSL_CTX* created = SSL_CTX_new(TLS_client_method());
        if (!created) {
          linkError_ = "link_tls_failed";
          closeLinkInternal(false);
          return FlovaLinkOpenStatus::Failed;
        }
        if (SSL_CTX_set_min_proto_version(created, TLS1_2_VERSION) != 1 ||
            SSL_CTX_set_default_verify_paths(created) != 1) {
          SSL_CTX_free(created);
          linkError_ = "link_tls_failed";
          closeLinkInternal(false);
          return FlovaLinkOpenStatus::Failed;
        }
        SSL_CTX_set_verify(created, SSL_VERIFY_PEER, nullptr);
        ctx_ = created;
      }
      ssl_ = SSL_new(ctx_);
      BIO_METHOD* bioMethod = noSigpipeBioMethod();
      BIO* bio = bioMethod ? BIO_new(bioMethod) : nullptr;
      in_addr ip4 = {};
      in6_addr ip6 = {};
      const bool numeric = inet_pton(AF_INET, resolver_->host, &ip4) == 1 ||
                           inet_pton(AF_INET6, resolver_->host, &ip6) == 1;
      if (!ssl_ || !bio) {
        if (bio) BIO_free(bio);
        linkError_ = "link_tls_failed";
        closeLinkInternal(false);
        return FlovaLinkOpenStatus::Failed;
      }
      BIO_set_data(bio, reinterpret_cast<void*>(static_cast<intptr_t>(socket_)));
      BIO_set_init(bio, 1);
      SSL_set_bio(ssl_, bio, bio);
      if (!numeric && SSL_set_tlsext_host_name(ssl_, resolver_->host) != 1) {
        linkError_ = "link_tls_failed";
        closeLinkInternal(false);
        return FlovaLinkOpenStatus::Failed;
      }
      X509_VERIFY_PARAM* verify = SSL_get0_param(ssl_);
      if (!verify) {
        linkError_ = "link_tls_failed";
        closeLinkInternal(false);
        return FlovaLinkOpenStatus::Failed;
      }
      X509_VERIFY_PARAM_set_hostflags(verify, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
      const int verified = numeric
                               ? X509_VERIFY_PARAM_set1_ip_asc(verify, resolver_->host)
                               : X509_VERIFY_PARAM_set1_host(verify, resolver_->host, 0);
      if (verified != 1) {
        linkError_ = "link_tls_failed";
        closeLinkInternal(false);
        return FlovaLinkOpenStatus::Failed;
      }
    }
    ERR_clear_error();
    errno = 0;
    const int result = SSL_connect(ssl_);
    if (result == 1) {
      tlsReady_ = true;
      linkError_ = "";
      return FlovaLinkOpenStatus::Connected;
    }
    const int error = SSL_get_error(ssl_, result);
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE ||
        (error == SSL_ERROR_SYSCALL && errno == EINTR))
      return FlovaLinkOpenStatus::InProgress;
    linkError_ = "link_tls_failed";
    closeLinkInternal(false);
    return FlovaLinkOpenStatus::Failed;
  }

  void closeLink() override { closeLinkInternal(true); }

  bool submitLinkWrite(const uint8_t* data, size_t length) override {
    if (!tlsReady_ || !data || !length || length > sizeof(tx_)) return false;
    if (txLength_ != txOffset_) return false;
    memcpy(tx_, data, length);
    txLength_ = length;
    txOffset_ = 0;
    return true;
  }

  bool serviceLinkWrite() override {
    if (!tlsReady_ || txOffset_ == txLength_) return true;
    ERR_clear_error();
    errno = 0;
    const int result = SSL_write(ssl_, tx_ + txOffset_,
                                 static_cast<int>(txLength_ - txOffset_));
    if (result > 0) {
      txOffset_ += static_cast<size_t>(result);
      if (txOffset_ == txLength_) txLength_ = txOffset_ = 0;
      return true;
    }
    const int error = SSL_get_error(ssl_, result);
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE ||
        (error == SSL_ERROR_SYSCALL && errno == EINTR))
      return true;
    linkError_ = "link_transport_write_failed";
    closeLinkInternal(false);
    return false;
  }

  bool linkWriteBusy() const override { return txLength_ != txOffset_; }
  flova::OtaInstallResult installOta(const FlovaLinkOtaOffer&) override {
    return flova::OtaInstallResult::ResourceUnavailable;
  }

  int readByte() {
    if (!available()) return -1;
    const uint8_t value = rx_[rxHead_];
    rxHead_ = (rxHead_ + 1) % sizeof(rx_);
    if (rxHead_ == rxTail_) rxHead_ = rxTail_ = 0;
    return value;
  }

 private:
  static constexpr size_t kMaxResolvedAddresses = 8;

  struct AddressEntry {
    struct sockaddr_storage address = {};
    socklen_t length = 0;
    int family = AF_UNSPEC;
    int type = SOCK_STREAM;
    int protocol = 0;
  };

  struct Resolver {
    char host[256] = {};
    uint16_t port = 0;
    AddressEntry addresses[kMaxResolvedAddresses] = {};
    size_t addressCount = 0;
    bool failed = false;
    std::atomic<bool> done{false};
  };

  static void* resolveWorker(void* raw) {
    std::unique_ptr<std::shared_ptr<Resolver>> holder(
        static_cast<std::shared_ptr<Resolver>*>(raw));
    const std::shared_ptr<Resolver>& result = *holder;
    char service[8] = {};
    snprintf(service, sizeof(service), "%u", static_cast<unsigned>(result->port));
    struct addrinfo hints = {};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    struct addrinfo* list = nullptr;
    if (getaddrinfo(result->host, service, &hints, &list) != 0 || !list) {
      result->failed = true;
    } else {
      for (struct addrinfo* cur = list;
           cur && result->addressCount < kMaxResolvedAddresses;
           cur = cur->ai_next) {
        if (!cur->ai_addr || cur->ai_addrlen > sizeof(AddressEntry::address)) continue;
        AddressEntry& entry = result->addresses[result->addressCount++];
        memcpy(&entry.address, cur->ai_addr, cur->ai_addrlen);
        entry.length = static_cast<socklen_t>(cur->ai_addrlen);
        entry.family = cur->ai_family;
        entry.type = cur->ai_socktype;
        entry.protocol = cur->ai_protocol;
      }
      freeaddrinfo(list);
      if (!result->addressCount) result->failed = true;
    }
    // Publish only after all result fields are ready. The captured ownership
    // also allows the transport to be destroyed before getaddrinfo returns.
    result->done.store(true);
    return nullptr;
  }

  FlovaLinkOpenStatus advanceOrFailTcp() {
    if (socket_ >= 0) {
      close(socket_);
      socket_ = -1;
    }
    connecting_ = false;
    ++addressIndex_;
    if (addressIndex_ < resolver_->addressCount) return FlovaLinkOpenStatus::InProgress;
    linkError_ = "link_tcp_failed";
    closeLinkInternal(false);
    return FlovaLinkOpenStatus::Failed;
  }

  void closeLinkInternal(bool graceful) {
    resolverActive_ = false;
    if (ssl_) {
      if (graceful && tlsReady_) {
        SSL_shutdown(ssl_);
        ERR_clear_error();
      }
      SSL_free(ssl_);
      ssl_ = nullptr;
    }
    if (socket_ >= 0) {
      close(socket_);
      socket_ = -1;
    }
    connecting_ = false;
    tlsReady_ = false;
    rxHead_ = rxTail_ = 0;
    txLength_ = txOffset_ = 0;
  }

  void fillRx() {
    if (!tlsReady_) return;
    const size_t freeBytes = (rxHead_ + sizeof(rx_) - rxTail_ - 1) % sizeof(rx_);
    if (!freeBytes) return;
    const size_t contiguous = rxTail_ >= rxHead_ ? sizeof(rx_) - rxTail_ : rxHead_ - rxTail_ - 1;
    const size_t count = contiguous < freeBytes ? contiguous : freeBytes;
    ERR_clear_error();
    errno = 0;
    const int result = SSL_read(ssl_, rx_ + rxTail_, static_cast<int>(count));
    if (result > 0) {
      rxTail_ = (rxTail_ + static_cast<size_t>(result)) % sizeof(rx_);
      return;
    }
    const int error = SSL_get_error(ssl_, result);
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE ||
        (error == SSL_ERROR_SYSCALL && errno == EINTR))
      return;
    linkError_ = "link_transport_read_failed";
    closeLinkInternal(false);
  }

  int socket_ = -1;
  bool connecting_ = false;
  bool tlsReady_ = false;
  std::shared_ptr<Resolver> resolver_;
  size_t addressIndex_ = 0;
  bool resolverActive_ = false;
  const char* linkError_ = "link_open_failed";
  SSL_CTX* ctx_ = nullptr;
  SSL* ssl_ = nullptr;
  uint8_t rx_[16384] = {};
  size_t rxHead_ = 0;
  size_t rxTail_ = 0;
  uint8_t tx_[512] = {};
  size_t txLength_ = 0;
  size_t txOffset_ = 0;
};

}  // namespace detail
}  // namespace flova_linux
