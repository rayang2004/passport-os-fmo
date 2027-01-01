#pragma once
// Called by the FMO worker. A closed window stops network work at the next I/O boundary.
void fmo_cloud_backup_poll(bool idle);
void fmo_cloud_backup_changed();
