/*---------------------------------------------------------------------------------------------
 *  Copyright (c) Microsoft Corporation. All rights reserved.
 *  Licensed under the MIT License. See License.txt in the project root for license information.
 *--------------------------------------------------------------------------------------------*/

#include <napi.h>
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <memory>
#include "cpu_worker.h"
#include "process_worker.h"

class SetOwnerOnlyAclWorker : public Napi::AsyncWorker {
 public:
  SetOwnerOnlyAclWorker(Napi::Env env, std::wstring path)
      : Napi::AsyncWorker(env),
        deferred_(Napi::Promise::Deferred::New(env)),
        path_(std::move(path)) {}

  Napi::Promise Promise() { return deferred_.Promise(); }

  void Execute() override {
    SE_TOKEN_USER tokenUser = {};
    DWORD returnedLength = 0;
    if (!GetTokenInformation(GetCurrentProcessToken(), TokenUser, &tokenUser, sizeof(tokenUser), &returnedLength)) {
      SetError("GetTokenInformation failed: " + std::to_string(GetLastError()));
      return;
    }

    LPWSTR rawSid = nullptr;
    if (!ConvertSidToStringSidW(tokenUser.User.Sid, &rawSid)) {
      SetError("ConvertSidToStringSidW failed: " + std::to_string(GetLastError()));
      return;
    }
    std::unique_ptr<wchar_t, decltype(&LocalFree)> sid(rawSid, &LocalFree);

    // Protected DACL with inheritable full control for the process user, SYSTEM and Administrators.
    const auto sddl = std::wstring(L"D:P(A;OICI;FA;;;") + sid.get() + L")(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
    PSECURITY_DESCRIPTOR rawDescriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &rawDescriptor, nullptr)) {
      SetError("ConvertStringSecurityDescriptorToSecurityDescriptorW failed: " + std::to_string(GetLastError()));
      return;
    }
    std::unique_ptr<void, decltype(&LocalFree)> descriptor(rawDescriptor, &LocalFree);

    PACL dacl = nullptr;
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    if (!GetSecurityDescriptorDacl(descriptor.get(), &present, &dacl, &defaulted)) {
      SetError("GetSecurityDescriptorDacl failed: " + std::to_string(GetLastError()));
      return;
    }
    if (!present || !dacl) {
      SetError("Owner-only security descriptor has no DACL.");
      return;
    }

    const DWORD result = SetNamedSecurityInfoW(
        &path_[0], SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
        nullptr, nullptr, dacl, nullptr);
    if (result != ERROR_SUCCESS) {
      SetError("SetNamedSecurityInfoW failed: " + std::to_string(result));
    }
  }

  void OnOK() override { deferred_.Resolve(Env().Undefined()); }
  void OnError(const Napi::Error& error) override { deferred_.Reject(error.Value()); }

 private:
  Napi::Promise::Deferred deferred_;
  std::wstring path_;
};

Napi::Value SetOwnerOnlyAcl(const Napi::CallbackInfo& args) {
  const auto env = args.Env();
  if (args.Length() != 1 || !args[0].IsString()) {
    throw Napi::TypeError::New(env, "SetOwnerOnlyAcl expects a path string.");
  }
  const auto path = args[0].As<Napi::String>().Utf16Value();
  if (path.empty() || path.find(u'\0') != std::u16string::npos) {
    throw Napi::TypeError::New(env, "SetOwnerOnlyAcl expects a non-empty path without null characters.");
  }
  auto* worker = new SetOwnerOnlyAclWorker(env, std::wstring(path.begin(), path.end()));
  const auto promise = worker->Promise();
  worker->Queue();
  return promise;
}

void GetProcessList(const Napi::CallbackInfo& args) {
  Napi::Env env(args.Env());

  if (args.Length() < 2) {
    throw Napi::TypeError::New(env, "GetProcessList expects two arguments.");
  }

  if (!args[0].IsFunction()) {
    throw Napi::TypeError::New(env, "The first argument of GetProcessList, callback, must be a function.");
  }

  if (!args[1].IsNumber()) {
    throw Napi::TypeError::New(env, "The second argument of GetProcessList, flags, must be a number.");
  }

  Napi::Function callback = args[0].As<Napi::Function>();
  DWORD flags = static_cast<DWORD>(args[1].As<Napi::Number>().Int32Value());
  auto* worker = new GetProcessesWorker(callback, flags);
  worker->Queue();
}

void GetProcessCpuUsage(const Napi::CallbackInfo& args) {
  Napi::Env env(args.Env());

  if (args.Length() < 2) {
    throw Napi::TypeError::New(env, "GetProcessCpuUsage expects two arguments.");
  }

  if (!args[0].IsArray()) {
    throw Napi::TypeError::New(env, "The first argument of GetProcessCpuUsage, processList, must be an array.");
  }

  if (!args[1].IsFunction()) {
    throw Napi::TypeError::New(env, "The second argument of GetProcessCpuUsage, callback, must be a function.");
  }

  // Read the ProcessTreeNode JS object
  Napi::Array processes = args[0].As<Napi::Array>();
  Napi::Function callback = args[1].As<Napi::Function>();
  auto* worker = new GetCPUWorker(callback, processes);
  worker->Queue();
}

Napi::Object Init(Napi::Env env, Napi::Object exports) {
  exports.Set("setOwnerOnlyAcl", Napi::Function::New(env, SetOwnerOnlyAcl));
  exports.Set("getProcessList", Napi::Function::New(env, GetProcessList));
  exports.Set("getProcessCpuUsage", Napi::Function::New(env, GetProcessCpuUsage));
  return exports;
}

NODE_API_MODULE(WindowsProcessTree, Init)
