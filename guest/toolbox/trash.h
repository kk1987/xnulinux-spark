/* Finder's Cmd-Delete on the host's shared folders, moved to Linux's Trash. See trash.m. */
#import <Foundation/Foundation.h>

/* A path in the shares as xnu-trashd takes it ("Downloads/a.txt"), or nil if the item is not a file in a share. */
NSString *share_path(NSURL *item);

@interface FinderTrash : NSObject
/* Sends one JSON object to the host's xnu-trashd: nil, or the error. */
@property(copy) NSString * (^send)(NSDictionary *request);
@property(copy) void (^failed)(NSString *error);
/* On or off, kept in the defaults (TrashSharedFiles). Turning it on asks for the permissions it lacks. */
@property(nonatomic) BOOL enabled;
/* On, permitted and watching the keyboard. */
@property(readonly) BOOL running;
- (void)start; /* at launch: watch if it is on, without asking for anything */
@end
