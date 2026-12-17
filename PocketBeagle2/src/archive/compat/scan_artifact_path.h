#pragma once
#include <stddef.h>
// The archive worker pins the validated files for the complete run.
int scan_artifact_resolve(const char *base, const char *object, const char *session,
                          const char *name, char *path, size_t capacity);
