#pragma once
#include <neko/types.hpp>

namespace neko::vfs { struct File; }
namespace neko::capability {

// Kernel-only identity, never copied to userspace. Neither a namespace
// owner cookie nor a path, minor number, PID, UID or raw integer fd is an
// authority. Issuer/object instances must originate in the native authority
// registry and both non-recycled generations must match.
struct Authority;
struct Object;
struct Identity {
    const Authority* issuer;
    uint64_t issuer_generation;
    const Object* object;
    uint64_t object_generation;
};

// A caller MUST own a real VFS File reference for the duration of these
// operations. Retain returns another reference to that exact typed File
// only when the private, live identity matches. It is not FD installation,
// user authorization, UID/eUID policy, or an operation grant.
bool matches(const Identity& expected, vfs::File* file);
vfs::File* retain(const Identity& expected, vfs::File* file);

// Integration-only harmless fixture. The supplied files are real held VFS
// refs, never a capability token. It verifies native type/identity, stale
// generations, revocation and actual VFS ref lifetime without publishing
// an authority, installing a capability FD or granting a device right.
bool fixture_check(vfs::File* metadata, vfs::File* untrusted);

// Deliberately NO generic issuer creation or production grant API. A
// future authenticated kernel policy owner and exact principal/exec/FD
// lease service must be established before issuing any capability FD.
}
