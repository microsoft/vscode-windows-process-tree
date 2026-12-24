/*---------------------------------------------------------------------------------------------
 *  Copyright (c) Microsoft Corporation. All rights reserved.
 *  Licensed under the MIT License. See License.txt in the project root for license information.
 *--------------------------------------------------------------------------------------------*/

#include "acl.h"

#include <windows.h>
#include <aclapi.h>

#include <array>
#include <cstdint>
#include <format>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace {

struct HandleDeleter {
  void operator()(HANDLE handle) const noexcept {
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
      CloseHandle(handle);
    }
  }
};

using ScopedHandle = std::unique_ptr<void, HandleDeleter>;

struct AclWorkResult {
  const char* api = nullptr;
  const char* message = nullptr;
  DWORD error_code = ERROR_SUCCESS;

  [[nodiscard]] bool ok() const noexcept {
    return error_code == ERROR_SUCCESS && message == nullptr;
  }
};

struct AclPromiseContext {
  explicit AclPromiseContext(Napi::Promise::Deferred deferred)
      : deferred(std::move(deferred)) {}

  Napi::Promise::Deferred deferred;
};

void OnAclWorkComplete(Napi::Env env,
                       Napi::Function /*js_callback*/,
                       AclPromiseContext* context,
                       AclWorkResult* raw_result) {
  std::unique_ptr<AclWorkResult> result(raw_result);
  if (env == nullptr || context == nullptr || result == nullptr) {
    return;
  }

  Napi::HandleScope scope(env);
  if (result->ok()) {
    context->deferred.Resolve(env.Undefined());
    return;
  }

  const std::string error_message =
      result->message != nullptr
          ? std::string(result->message)
          : std::format("{} failed: {}", result->api, result->error_code);
  context->deferred.Reject(Napi::Error::New(env, error_message).Value());
}

using AclTsfn = Napi::TypedThreadSafeFunction<AclPromiseContext,
                                              AclWorkResult,
                                              OnAclWorkComplete>;

struct AclWorkItem {
  std::wstring path;
  AclTsfn tsfn;
};

constexpr size_t kMaxAclSize =
    sizeof(ACL) +
    3 * (sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + SECURITY_MAX_SID_SIZE);

struct OwnerOnlyDacls {
  alignas(DWORD) std::array<BYTE, kMaxAclSize> file_acl_buf{};
  alignas(DWORD) std::array<BYTE, kMaxAclSize> dir_acl_buf{};
  AclWorkResult init_error{};

  [[nodiscard]] PACL file_dacl() noexcept {
    return reinterpret_cast<PACL>(file_acl_buf.data());
  }
  [[nodiscard]] PACL dir_dacl() noexcept {
    return reinterpret_cast<PACL>(dir_acl_buf.data());
  }
};

[[nodiscard]] AclWorkResult BuildAcl(std::span<BYTE> buffer,
                                     std::span<const PSID> sids,
                                     DWORD ace_flags) noexcept {
  PACL dacl = reinterpret_cast<PACL>(buffer.data());
  if (!InitializeAcl(
          dacl, static_cast<DWORD>(buffer.size()), ACL_REVISION)) {
    return {.api = "InitializeAcl", .error_code = GetLastError()};
  }

  for (PSID sid : sids) {
    if (!AddAccessAllowedAceEx(
            dacl, ACL_REVISION, ace_flags, FILE_ALL_ACCESS, sid)) {
      return {.api = "AddAccessAllowedAceEx", .error_code = GetLastError()};
    }
  }
  return {};
}

[[nodiscard]] OwnerOnlyDacls CreateOwnerOnlyDacls() noexcept {
  OwnerOnlyDacls dacls{};

  SE_TOKEN_USER token_user{};
  DWORD returned_length = 0;
  if (!GetTokenInformation(GetCurrentProcessToken(),
                           TokenUser,
                           &token_user,
                           sizeof(token_user),
                           &returned_length)) {
    dacls.init_error = {
        .api = "GetTokenInformation", .error_code = GetLastError()};
    return dacls;
  }

  alignas(DWORD) std::array<BYTE, SECURITY_MAX_SID_SIZE> system_sid_buf{};
  DWORD system_sid_size = static_cast<DWORD>(system_sid_buf.size());
  if (!CreateWellKnownSid(WinLocalSystemSid,
                          nullptr,
                          system_sid_buf.data(),
                          &system_sid_size)) {
    dacls.init_error = {
        .api = "CreateWellKnownSid", .error_code = GetLastError()};
    return dacls;
  }

  alignas(DWORD) std::array<BYTE, SECURITY_MAX_SID_SIZE> admins_sid_buf{};
  DWORD admins_sid_size = static_cast<DWORD>(admins_sid_buf.size());
  if (!CreateWellKnownSid(WinBuiltinAdministratorsSid,
                          nullptr,
                          admins_sid_buf.data(),
                          &admins_sid_size)) {
    dacls.init_error = {
        .api = "CreateWellKnownSid", .error_code = GetLastError()};
    return dacls;
  }

  std::array<PSID, 3> sids{};
  size_t sid_count = 0;
  PSID user_sid = token_user.User.Sid;
  PSID system_sid = system_sid_buf.data();
  PSID admins_sid = admins_sid_buf.data();

  sids[sid_count++] = user_sid;
  if (!EqualSid(user_sid, system_sid)) {
    sids[sid_count++] = system_sid;
  }
  if (!EqualSid(user_sid, admins_sid)) {
    sids[sid_count++] = admins_sid;
  }

  const std::span<const PSID> unique_sids(sids.data(), sid_count);
  dacls.init_error = BuildAcl(dacls.file_acl_buf, unique_sids, 0);
  if (!dacls.init_error.ok()) {
    return dacls;
  }
  dacls.init_error = BuildAcl(dacls.dir_acl_buf,
                              unique_sids,
                              OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE);
  return dacls;
}

// The process token's user SID and wellknown SYSTEM/Administrators SIDs are
// immutable for the lifetime of the process, and SetSecurityInfo /
// SetNamedSecurityInfoW treat the input PACL as read only. Caching avoids
// repeating token/SID/ACL setup on every call and has trivial destruction.
[[nodiscard]] OwnerOnlyDacls& GetCachedOwnerOnlyDacls() noexcept {
  static OwnerOnlyDacls cached = CreateOwnerOnlyDacls();
  return cached;
}

[[nodiscard]] std::wstring Utf16ToWideString(std::u16string_view input) {
  std::wstring out;
  out.reserve(input.size());
  if constexpr (sizeof(wchar_t) == sizeof(char16_t)) {
    out.assign(input.begin(), input.end());
  } else {
    for (size_t i = 0; i < input.size(); ++i) {
      const char16_t unit = input[i];
      if (unit >= 0xD800 && unit <= 0xDBFF && i + 1 < input.size()) {
        const char16_t low = input[i + 1];
        if (low >= 0xDC00 && low <= 0xDFFF) {
          const uint32_t code_point =
              0x10000u + ((static_cast<uint32_t>(unit - 0xD800) << 10) |
                          static_cast<uint32_t>(low - 0xDC00));
          out.push_back(static_cast<wchar_t>(code_point));
          ++i;
          continue;
        }
      }
      out.push_back(static_cast<wchar_t>(unit));
    }
  }
  return out;
}

[[nodiscard]] bool IsSymlinkOrJunction(
    const FILE_ATTRIBUTE_TAG_INFO& info) noexcept {
  if ((info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
    return false;
  }
  return info.ReparseTag == IO_REPARSE_TAG_SYMLINK ||
         info.ReparseTag == IO_REPARSE_TAG_MOUNT_POINT;
}

[[nodiscard]] AclWorkResult ApplyOwnerOnlyAcl(std::wstring& path) noexcept {
  // Open without following reparse points so we can reject symlinks and
  // junctions while still allowing non-link reparse points such as cloud
  // placeholders. READ_CONTROL is required alongside WRITE_DAC when
  // SetSecurityInfo sets PROTECTED_DACL.
  HANDLE raw_handle = CreateFileW(
      path.c_str(),
      FILE_READ_ATTRIBUTES | READ_CONTROL | WRITE_DAC,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr,
      OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
      nullptr);
  if (raw_handle == INVALID_HANDLE_VALUE) {
    return {.api = "CreateFileW", .error_code = GetLastError()};
  }
  ScopedHandle handle(raw_handle);

  FILE_ATTRIBUTE_TAG_INFO tag_info{};
  if (!GetFileInformationByHandleEx(
          handle.get(), FileAttributeTagInfo, &tag_info, sizeof(tag_info))) {
    return {.api = "GetFileInformationByHandleEx",
            .error_code = GetLastError()};
  }
  if (IsSymlinkOrJunction(tag_info)) {
    return {.message = "SetOwnerOnlyAcl does not operate on symbolic links or "
                       "junctions.",
            .error_code = ERROR_CANT_RESOLVE_FILENAME};
  }

  OwnerOnlyDacls& dacls = GetCachedOwnerOnlyDacls();
  if (!dacls.init_error.ok()) {
    return dacls.init_error;
  }

  constexpr SECURITY_INFORMATION kSecurityInfo =
      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION;
  const bool is_directory =
      (tag_info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  if (!is_directory) {
    // Apply directly to the already validated file handle to avoid TOCTOU.
    const DWORD result = SetSecurityInfo(
        handle.get(), SE_FILE_OBJECT, kSecurityInfo, nullptr, nullptr,
        dacls.file_dacl(), nullptr);
    if (result != ERROR_SUCCESS) {
      return {.api = "SetSecurityInfo", .error_code = result};
    }
    return {};
  }

  // Directories require SetNamedSecurityInfoW so Windows propagates inheritable
  // ACEs to existing children.
  handle.reset();
  const DWORD result = SetNamedSecurityInfoW(
      path.data(), SE_FILE_OBJECT, kSecurityInfo, nullptr, nullptr,
      dacls.dir_dacl(), nullptr);
  if (result != ERROR_SUCCESS) {
    return {.api = "SetNamedSecurityInfoW", .error_code = result};
  }
  return {};
}

void CALLBACK RunSetOwnerOnlyAcl(PTP_CALLBACK_INSTANCE /*instance*/,
                                 PVOID raw_item) {
  std::unique_ptr<AclWorkItem> item(static_cast<AclWorkItem*>(raw_item));
  auto result = std::make_unique<AclWorkResult>(ApplyOwnerOnlyAcl(item->path));

  // If the Node environment is closing, NonBlockingCall returns napi_closing
  // and unique_ptr frees result cleanly on this thread.
  if (item->tsfn.NonBlockingCall(result.get()) == napi_ok) {
    result.release();
  }
  item->tsfn.Release();
}

}  // namespace

Napi::Value SetOwnerOnlyAcl(const Napi::CallbackInfo& args) {
  Napi::Env env = args.Env();
  if (args.Length() != 1 || !args[0].IsString()) {
    throw Napi::TypeError::New(env, "SetOwnerOnlyAcl expects a path string.");
  }

  const std::u16string utf16_path = args[0].As<Napi::String>().Utf16Value();
  if (utf16_path.empty() || utf16_path.find(u'\0') != std::u16string::npos) {
    throw Napi::TypeError::New(
        env,
        "SetOwnerOnlyAcl expects a non empty path without null characters.");
  }

  auto work_item = std::make_unique<AclWorkItem>();
  work_item->path = Utf16ToWideString(utf16_path);

  auto promise_ctx =
      std::make_unique<AclPromiseContext>(Napi::Promise::Deferred::New(env));
  Napi::Promise promise = promise_ctx->deferred.Promise();
  AclPromiseContext* promise_ctx_raw = promise_ctx.get();

  AclTsfn tsfn = AclTsfn::New(
      env,
      "windows-process-tree:setOwnerOnlyAcl",
      /*maxQueueSize=*/1,
      /*initialThreadCount=*/1,
      promise_ctx_raw,
      [](Napi::Env /*env*/, void* /*data*/, AclPromiseContext* ctx) {
        delete ctx;
      });
  promise_ctx.release();
  work_item->tsfn = tsfn;

  if (!TrySubmitThreadpoolCallback(
          RunSetOwnerOnlyAcl, work_item.get(), nullptr)) {
    const DWORD error = GetLastError();
    promise_ctx_raw->deferred.Reject(
        Napi::Error::New(
            env, std::format("TrySubmitThreadpoolCallback failed: {}", error))
            .Value());
    tsfn.Abort();
    return promise;
  }

  work_item.release();
  return promise;
}
