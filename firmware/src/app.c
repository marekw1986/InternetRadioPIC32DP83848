/*******************************************************************************
  MPLAB Harmony Application Source File

  Company:
    Microchip Technology Inc.

  File Name:
    app.c

  Summary:
    This file contains the source code for the MPLAB Harmony application.

  Description:
    This file contains the source code for the MPLAB Harmony application.  It
    implements the logic of the application's state machine and it may call
    API routines of other MPLAB Harmony modules in the system, such as drivers,
    system services, and middleware.  However, it does not call any of the
    system interfaces (such as the "Initialize" and "Tasks" functions) of any of
    the modules in the system or make any assumptions about when those functions
    are called.  That is the responsibility of the configuration-specific system
    files.
 *******************************************************************************/

// *****************************************************************************
// *****************************************************************************
// Section: Included Files
// *****************************************************************************
// *****************************************************************************

#include <stdio.h>
#include "system/debug/sys_debug.h"
#include "app.h"
#include "system_config.h"
#include "system_definitions.h"
#include "FreeRTOS.h"
#include "task.h"
#include "usb/usb_host.h"
#include "usb/usb_host_msd.h"
#include "vs1053/vs1053.h"
#include "io/buttons.h"
#include "io/rotary.h"
#include "system/fs/sys_fs.h"
#include "tcpip/tcpip.h"
#include "tcpip/http_net.h"
#include "http_net_print.h"
#include "lcd/hd44780.h"
#include "lcd/ui.h"
#include "lcd/i2c.h"
#include "radio/si4735.h"
#include "radio/si4735_test.h"
#include "common.h"
#include "stream_list.h"
#include "mqtt/mqtt_ha.h"
#include "flash/sst25.h"
#include "flash/flash_cmd.h"
#include "settings/settings.h"

/* The SPI flash is mounted almost at once, the whole time passes only if it is broken */
#define SETTINGS_FLASH_TIMEOUT_MS   3000
/* Settings and stations are imported from the SD card only if it is mounted within this
   time after start. The card is detected after a second or more, nothing waits for it. */
#define IMPORT_TIME_MS              10000

// *****************************************************************************
// *****************************************************************************
// Section: Global Data Definitions
// *****************************************************************************
// *****************************************************************************

// *****************************************************************************
/* Application Data

  Summary:
    Holds application data

  Description:
    This structure holds the application's data.

  Remarks:
    This structure should be initialized by the APP_Initialize function.

    Application strings and buffers are be defined outside this structure.
*/

APP_DATA appData;

// *****************************************************************************
// *****************************************************************************
// Section: Application Callback Functions
// *****************************************************************************
// *****************************************************************************

/* TODO:  Add any necessary callback functions.
*/

// *****************************************************************************
// *****************************************************************************
// Section: Application Local Functions
// *****************************************************************************
// *****************************************************************************


/* TODO:  Add any necessary local functions.
*/

// *****************************************************************************
// *****************************************************************************
// Section: Application Initialization and State Machine Functions
// *****************************************************************************
// *****************************************************************************

/*******************************************************************************
  Function:
    void APP_Initialize ( void )

  Remarks:
    See prototype in app.h.
 */

void APP_SYSFSEventHandler(SYS_FS_EVENT event, void *mountName, uintptr_t context);

void APP_Initialize ( void )
{
    /* Place the App state machine in its initial state. */
    appData.state = APP_STATE_INIT;
    appData.sdCardConnected = false;
    appData.usbDriveConnected = false;
    appData.flashConnected = false;
    appData.flashNotFormatted = false;
    appData.importDone = false;
    /* The file system task mounts drives as soon as the scheduler starts */
    SYS_FS_EventHandlerSet((void *)APP_SYSFSEventHandler, (uintptr_t)NULL);
    sst25_init();
    flash_cmd_init();
    settings_init();
    /* TODO: Initialize your application's state machine and other
     * parameters.
     */
}


// *****************************************************************************
/* Function:
    USB_HOST_EVENT_RESPONSE APP_USBHostEventHandler 
    (
        USB_HOST_EVENT event, 
        void * eventData, 
        uintptr_t context
    )
  Summary:
    This function processes USB Host Layer Events.
  Description:
    This function processes USB Host Layer Events.
  Remarks:
    None.
*/    

USB_HOST_EVENT_RESPONSE APP_USBHostEventHandler (USB_HOST_EVENT event, void * eventData, uintptr_t context)
{
    switch (event)
    {
        case USB_HOST_EVENT_DEVICE_UNSUPPORTED:
            break;
        default:
            break;
    }

    return(USB_HOST_EVENT_RESPONSE_NONE);
}

// *****************************************************************************
/* Function:
    void APP_SYSFSEventHandler
    (
        SYS_FS_EVENT event, 
        void *mountName, 
        uintptr_t context
    )
  Summary:
    This function processes File System Events.
  Description:
    This function processes File System Events.
  Remarks:
    None.
*/    

void APP_SYSFSEventHandler(SYS_FS_EVENT event, void *mountName, uintptr_t context)
{
    switch(event)
    {
        case SYS_FS_EVENT_MOUNT:

            if(0 == strcmp((const char *)mountName,"/mnt/myDrive0"))
            {
                appData.sdCardConnected  = true;
            }

            else if(0 == strcmp((const char *)mountName,"/mnt/myDrive1"))
            {
                appData.usbDriveConnected = true;
            }

            else if(0 == strcmp((const char *)mountName, FLASH_MOUNT_NAME))
            {
                appData.flashConnected = true;
                SYS_CONSOLE_PRINT("SPI flash mounted\r\n");
            }
            break;

        case SYS_FS_EVENT_MOUNT_WITH_NO_FILESYSTEM:

            if(0 == strcmp((const char *)mountName, FLASH_MOUNT_NAME))
            {
                appData.flashNotFormatted = true;
                SYS_CONSOLE_PRINT("SPI flash is not formatted, use flashformat command\r\n");
            }
            break;

        case SYS_FS_EVENT_UNMOUNT:

            if(0 == strcmp((const char *)mountName,"/mnt/myDrive0"))
            {
                appData.sdCardConnected  = false;
            }

            else if(0 == strcmp((const char *)mountName,"/mnt/myDrive1"))
            {
                appData.usbDriveConnected = false;
            }

            break;

        default:
            break;
    }
}


/******************************************************************************
  Function:
    void APP_Tasks ( void )

  Remarks:
    See prototype in app.h.
 */

void APP_Tasks ( void )
{
    SYS_STATUS tcpipStat;
    SYS_STATUS usbHostStat;
    
    /* Check the application's current state. */
    switch ( appData.state )
    {
        /* Application's initial state. */
        case APP_STATE_INIT:
        {
            SYS_CONSOLE_PRINT("Initializing user app\r\n");
            SYS_CONSOLE_PRINT("RCON: %d\r\n", RCON);
            reset_info_print(RCON);
            RCON = 0;
            lcd_init();
            lcd_cls();
            ui_init();          
            
            VS1053_init();
            VS1053_setVolume(50);
//            si4735_comms_test();
            si4735_init();
            vTaskDelay(100);
            USB_HOST_EventHandlerSet(APP_USBHostEventHandler, 0);            
            USB_HOST_BusEnable(0);            
            appData.state = APP_STATE_USB_HOST_WAIT_INIT;
        }
        
        case APP_STATE_USB_HOST_WAIT_INIT:
        {
            usbHostStat = USB_HOST_Status(sysObj.usbHostObject0);
            if(usbHostStat < 0) {
                // some error occurred
                SYS_CONSOLE_PRINT("USB HOST initialization failed!\r\n");
            }
            else if (usbHostStat == SYS_STATUS_READY) {
                //USBHost is ready
                SYS_CONSOLE_PRINT("USB Host initialized\r\n");
                appData.settingsTimer = millis();
                appData.state = APP_STATE_LOAD_SETTINGS;
            }
            break;
        }
        
        case APP_STATE_LOAD_SETTINGS:
        {
            if ( appData.flashConnected || appData.flashNotFormatted ||
                 ((uint32_t)(millis() - appData.settingsTimer) > SETTINGS_FLASH_TIMEOUT_MS) ) {
                settings_load(appData.flashConnected);
                appData.state = APP_STATE_MOUNT_DRIVES;
            }
            break;
        }
        
        case APP_STATE_MOUNT_DRIVES:
        {   
            if ( /*appData.sdCardConnected &&*/ appData.usbDriveConnected) {
                appData.state = APP_STATE_TCPIP_WAIT_INIT;
                // The list is on the SPI flash, web pages are on the USB drive
                initialize_stream_list();
            }
            
            break;
        }
        
        case APP_STATE_TCPIP_WAIT_INIT:
        {
            tcpipStat = TCPIP_STACK_Status(sysObj.tcpip);
            if(tcpipStat < 0) {
                // some error occurred
                SYS_CONSOLE_PRINT("TCP/IP stack initialization failed!\r\n");
            }
            else if (tcpipStat == SYS_STATUS_READY) {
                //TCP/IP stack is ready
                HTTP_APP_Initialize();
                mqtt_ha_init();
                si4735_am_test_init();
                appData.state = APP_STATE_INIT_FINALIZE;
            }
            break;
        }
        
        case APP_STATE_INIT_FINALIZE:
        {
            bool appInitialized = true;

            if (appInitialized) {
                appData.state = APP_STATE_SERVICE_TASKS;
            }
            appData.state = APP_STATE_SERVICE_TASKS;
            break;
        }

        case APP_STATE_SERVICE_TASKS:
        {
            VS1053_handle();   
            ui_handle();
            mqtt_ha_handle();
            si4735_am_test_handle();
            break;
        }

        /* TODO: implement your application state machine.*/


        /* The default state should never be executed. */
        default:
        {
            /* TODO: Handle error in application's state machine. */
            break;
        }
    }
    settings_handle();
    if (!appData.importDone && appData.state > APP_STATE_LOAD_SETTINGS) {
        if (millis() > IMPORT_TIME_MS) { appData.importDone = true; }
        else if (appData.sdCardConnected && appData.flashConnected) {
            appData.importDone = true;
            bool imported = settings_import();
            if (stream_list_import()) { imported = true; }
            if (imported) {
                SYS_CONSOLE_PRINT("Restarting to use the imported files\r\n");
                vTaskDelay(pdMS_TO_TICKS(100));     // for the UART
                SYS_RESET_SoftwareReset();
            }
        }
    }
    WDT_Clear();
    reset_info_app_alive();
    vTaskDelay(1);
}


/*******************************************************************************
 End of File
 */
