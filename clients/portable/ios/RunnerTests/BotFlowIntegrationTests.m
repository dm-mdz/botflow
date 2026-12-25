@import XCTest;
#if __has_include(<integration_test/IntegrationTestIosTest.h>)
#import <integration_test/IntegrationTestIosTest.h>
#elif __has_include("IntegrationTestIosTest.h")
#import "IntegrationTestIosTest.h"
#import "FLTIntegrationTestRunner.h"
#else
@import integration_test;
#endif

// Bridges Flutter `integration_test/` Dart suites into native XCTest + XCTAttachment screenshots.
INTEGRATION_TEST_IOS_RUNNER(BotFlowIntegrationTests)
