#pragma once

// FSearch Everything started out as a build of FSearch and kept FSearch's folders until it got its own name. On the
// first start it takes over FSearch's settings, database and search history (copies, FSearch keeps its own), and the
// thumbnails and login entry that only those builds made. Nothing happens if FSearch Everything has settings already,
// or FSearch was never used.
void
fsearch_migration_import_fsearch_data(void);
