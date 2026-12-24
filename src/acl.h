/*---------------------------------------------------------------------------------------------
 *  Copyright (c) Microsoft Corporation. All rights reserved.
 *  Licensed under the MIT License. See License.txt in the project root for license information.
 *--------------------------------------------------------------------------------------------*/

#ifndef SRC_ACL_H_
#define SRC_ACL_H_

#include <napi.h>

Napi::Value SetOwnerOnlyAcl(const Napi::CallbackInfo& args);

#endif  // SRC_ACL_H_
