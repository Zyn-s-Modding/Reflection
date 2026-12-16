
#pragma once

#include "Importers/Constructor/ObjectImporter.h"

class IMediaPlayerImporter : public IObjectImporter {
};

REGISTER_IMPORTER(IMediaPlayerImporter, {
	TEXT("MediaPlayer")
}, "Media Assets");
