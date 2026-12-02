/* Copyright Reflection Contributors 2024-2026 */

#include "Utilities/ContentBrowser.h"

/* Static data, kept out of the header so it builds as C++14 */
FScopedImportBrowse* FScopedImportBrowse::Active = nullptr;
