/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */
/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "signature.h"

bool signature_matches(const uint8_t *image, size_t size, size_t offset,
                       const Signature *signature)
{
    if (offset > size || size - offset < signature->count)
        return false;
    for (size_t index = 0; index < signature->count; ++index) {
        if (signature->bytes[index] != ANY && image[offset + index] != signature->bytes[index])
            return false;
    }
    return true;
}

bool signature_find_unique(const uint8_t *image, size_t size, const Signature *signature,
                           size_t *found)
{
    bool seen = false;
    for (size_t offset = 0; offset + signature->count <= size; ++offset) {
        if (signature_matches(image, size, offset, signature)) {
            if (seen)
                return false;
            *found = offset;
            seen = true;
        }
    }
    return seen;
}
