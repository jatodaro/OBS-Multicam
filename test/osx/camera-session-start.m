// Exercise the installed camera plugin's start method without requiring a camera.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

@interface TestSession : NSObject
@property (getter=isRunning) BOOL running;
@property BOOL rejectStart;
@property NSUInteger attempts;
@end

@implementation TestSession
- (void)startRunning
{
    self.attempts++;
    if (self.rejectStart) {
        [NSException raise:NSGenericException format:@"Session rejected startRunning"];
    }
    self.running = YES;
}
@end

@interface TestCapture : NSObject
@property (strong) TestSession *session;
@property BOOL loggedError;
@end

@implementation TestCapture
- (void)AVCaptureLog:(int)level withFormat:(NSString *)format, ...
{
    va_list args;
    va_start(args, format);
    NSString *message = [[NSString alloc] initWithFormat:format arguments:args];
    va_end(args);
    self.loggedError = [message containsString:@"Session rejected startRunning"];
}
@end

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        if (argc != 2)
            return 1;
        NSError *error = nil;
        if (![[NSBundle bundleWithPath:@(argv[1])] loadAndReturnError:&error]) {
            NSLog(@"Cannot load mac-avcapture: %@", error);
            return 1;
        }
        SEL selector = NSSelectorFromString(@"startCaptureSession");
        Method method = class_getInstanceMethod(NSClassFromString(@"OBSAVCapture"), selector);
        if (!method)
            return 1;
        void (*start)(id, SEL) = (void (*)(id, SEL))method_getImplementation(method);
        TestCapture *capture = [TestCapture new];
        capture.session = [TestSession new];
        capture.session.rejectStart = YES;
        start(capture, selector);
        if (!capture.loggedError || capture.session.isRunning)
            return 1;
        capture.session.rejectStart = NO;
        start(capture, selector);
        start(capture, selector);
        if (!capture.session.isRunning || capture.session.attempts != 2)
            return 1;
        NSLog(@"Verified camera start rejection and retry");
    }
    return 0;
}
