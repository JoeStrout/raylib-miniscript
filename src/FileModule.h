//
//  FileModule.h
//  raylib-miniscript
//
//  File module intrinsics for MiniScript
//

#ifndef FILEMODULE_H
#define FILEMODULE_H

#include "miniscript.h"

void AddFileModuleIntrinsics();

// Adds `unmount`, `mountDropped` and `clearDroppedFiles` to the trusted
// interpreter's private env.  Their file-module versions are removed at the
// sandbox latch, since no program may change what is mounted; the trusted
// interpreter's disk UI still must.  For SetTrustedEnvProvider.
void AddTrustedFileFunctions(MiniScript::ValueDict& env);

#endif // FILEMODULE_H
