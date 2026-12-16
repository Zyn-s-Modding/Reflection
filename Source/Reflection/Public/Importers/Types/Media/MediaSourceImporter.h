
#pragma once

#include "Importers/Constructor/ObjectImporter.h"

class IMediaSourceImporter : public IObjectImporter {
};

REGISTER_IMPORTER(IMediaSourceImporter, {
	TEXT("MediaSource")
}, "Media Assets");
