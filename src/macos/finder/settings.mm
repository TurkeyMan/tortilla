#include "finder.h"
#import <FinderSync/FinderSync.h>

void tortilla::manage_finder_extension()
{
    [FIFinderSyncController showExtensionManagementInterface];
}
