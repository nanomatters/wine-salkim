/*
 * Copyright 2009 Maarten Lankhorst
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdarg.h>
#include <wchar.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#define COBJMACROS
#include "windef.h"
#include "winbase.h"
#include "winnls.h"
#include "winreg.h"
#include "wine/debug.h"
#include "wine/list.h"

#include "initguid.h"
#include "ole2.h"
#include "mmdeviceapi.h"
#include "dshow.h"
#include "dsound.h"
#include "audioclient.h"
#include "endpointvolume.h"
#include "audiopolicy.h"
#include "spatialaudioclient.h"
#include "setupapi.h"

#include "mmdevapi_private.h"
#include "devpkey.h"

WINE_DEFAULT_DEBUG_CHANNEL(mmdevapi);

DEFINE_GUID(GUID_NULL,0,0,0,0,0,0,0,0,0,0,0);

#define WINE_REG_PROP_MAGIC 0xbeef
struct reg_prop_serialized {
    VARTYPE vt;
    WORD unk; /* Uninitialized memory on native, we store a magic value here. */
    ULONG elems;
    BYTE data[];
};

static HKEY key_render;
static HKEY key_capture;

typedef struct MMDevPropStoreImpl
{
    IPropertyStore IPropertyStore_iface;
    LONG ref;
    MMDevice *parent;
    DWORD access;
} MMDevPropStore;

typedef struct MMDevEnumImpl
{
    IMMDeviceEnumerator IMMDeviceEnumerator_iface;
    LONG ref;
} MMDevEnumImpl;

static MMDevice *MMDevice_def_rec, *MMDevice_def_play;
static const IMMDeviceEnumeratorVtbl MMDevEnumVtbl;
static const IMMDeviceCollectionVtbl MMDevColVtbl;
static const IMMDeviceVtbl MMDeviceVtbl;
static const IPropertyStoreVtbl MMDevPropVtbl;
static const IMMEndpointVtbl MMEndpointVtbl;

static MMDevEnumImpl enumerator;
static void endpoint_notifications_addref(void);
static void endpoint_notifications_release(void);
static struct list device_list = LIST_INIT(device_list);
static CRITICAL_SECTION device_lock;
static CRITICAL_SECTION_DEBUG device_lock_debug =
{
    0, 0, &device_lock,
    { &device_lock_debug.ProcessLocksList, &device_lock_debug.ProcessLocksList },
    0, 0, { (DWORD_PTR)(__FILE__ ": device_lock") }
};
static CRITICAL_SECTION device_lock = { &device_lock_debug, -1, 0, 0, 0, 0 };

typedef struct MMDevColImpl
{
    IMMDeviceCollection IMMDeviceCollection_iface;
    LONG ref;
    IMMDevice **devices;
    UINT devices_count;
} MMDevColImpl;

typedef struct IPropertyBagImpl {
    IPropertyBag IPropertyBag_iface;
    GUID devguid;
} IPropertyBagImpl;

static const IPropertyBagVtbl PB_Vtbl;

typedef struct IConnectorImpl {
    IConnector IConnector_iface;
    LONG ref;
} IConnectorImpl;

typedef struct IDeviceTopologyImpl {
    IDeviceTopology IDeviceTopology_iface;
    LONG ref;
} IDeviceTopologyImpl;

static HRESULT MMDevPropStore_Create(MMDevice *This, DWORD access, IPropertyStore **ppv);

static inline MMDevPropStore *impl_from_IPropertyStore(IPropertyStore *iface)
{
    return CONTAINING_RECORD(iface, MMDevPropStore, IPropertyStore_iface);
}

static inline MMDevEnumImpl *impl_from_IMMDeviceEnumerator(IMMDeviceEnumerator *iface)
{
    return CONTAINING_RECORD(iface, MMDevEnumImpl, IMMDeviceEnumerator_iface);
}

static inline MMDevColImpl *impl_from_IMMDeviceCollection(IMMDeviceCollection *iface)
{
    return CONTAINING_RECORD(iface, MMDevColImpl, IMMDeviceCollection_iface);
}

static inline IPropertyBagImpl *impl_from_IPropertyBag(IPropertyBag *iface)
{
    return CONTAINING_RECORD(iface, IPropertyBagImpl, IPropertyBag_iface);
}

static HRESULT DeviceTopology_Create(IMMDevice *device, IDeviceTopology **ppv);

static inline IConnectorImpl *impl_from_IConnector(IConnector *iface)
{
    return CONTAINING_RECORD(iface, IConnectorImpl, IConnector_iface);
}

static inline IDeviceTopologyImpl *impl_from_IDeviceTopology(IDeviceTopology *iface)
{
    return CONTAINING_RECORD(iface, IDeviceTopologyImpl, IDeviceTopology_iface);
}

static const WCHAR propkey_formatW[] = L"{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X},%d";

struct device
{
    struct list entry;
    GUID        guid;
    EDataFlow   flow;
    char        name[];
};

static struct list devices_cache = LIST_INIT( devices_cache );

static void add_device_to_cache( const GUID *guid, const char *name, EDataFlow flow )
{
    struct device *dev;

    if (!(dev = malloc( offsetof( struct device, name[strlen(name) + 1] )))) return;
    dev->guid = *guid;
    dev->flow = flow;
    strcpy( dev->name, name );
    list_add_tail( &devices_cache, &dev->entry );
}

static struct device *find_device_in_cache( const GUID *guid )
{
    struct device *dev;

    LIST_FOR_EACH_ENTRY( dev, &devices_cache, struct device, entry )
        if (IsEqualGUID( guid, &dev->guid )) return dev;
    return NULL;
}

static BOOL get_device_name_from_guid_locked( const GUID *guid, char **name, EDataFlow *flow )
{
    struct device *dev;
    WCHAR key_name[MAX_PATH];
    DWORD index = 0;
    HKEY key;

    if ((dev = find_device_in_cache( guid )))
    {
        *name = strdup(dev->name);
        *flow = dev->flow;
        return *name != NULL;
    }

    swprintf( key_name, ARRAY_SIZE(key_name), L"Software\\Wine\\Drivers\\%s\\devices", drvs.module_name );
    if (RegOpenKeyExW( HKEY_CURRENT_USER, key_name, 0, KEY_READ | KEY_WOW64_64KEY, &key )) return FALSE;

    for (;;)
    {
        DWORD size, type;
        LSTATUS status;
        GUID reg_guid;
        HKEY dev_key;

        size = ARRAY_SIZE(key_name);
        if (RegEnumKeyExW( key, index++, key_name, &size, NULL, NULL, NULL, NULL )) break;
        if (RegOpenKeyExW( key, key_name, 0, KEY_READ | KEY_WOW64_64KEY, &dev_key )) continue;
        size = sizeof(reg_guid);
        status = RegQueryValueExW( dev_key, L"guid", 0, &type, (BYTE *)&reg_guid, &size );
        RegCloseKey(dev_key);
        if (status || type != REG_BINARY || size != sizeof(reg_guid)) continue;
        if (!IsEqualGUID( &reg_guid, guid )) continue;
        if (key_name[0] == '0') *flow = eRender;
        else if (key_name[0] == '1') *flow = eCapture;
        else continue;

        RegCloseKey( key );
        TRACE( "Found matching device key %s for %s\n", wine_dbgstr_w(key_name), debugstr_guid(guid) );
        size = WideCharToMultiByte( CP_UNIXCP, 0, key_name + 2, -1, NULL, 0, NULL, NULL );
        if (!(*name = malloc( size ))) return FALSE;
        WideCharToMultiByte( CP_UNIXCP, 0, key_name + 2, -1, *name, size, NULL, NULL );
        add_device_to_cache( guid, *name, *flow );
        return TRUE;
    }
    RegCloseKey( key );
    WARN( "No matching device in registry for %s\n", debugstr_guid(guid) );
    return FALSE;
}

BOOL get_device_name_from_guid( const GUID *guid, char **name, EDataFlow *flow )
{
    BOOL result;

    EnterCriticalSection(&device_lock);
    result = get_device_name_from_guid_locked(guid, name, flow);
    LeaveCriticalSection(&device_lock);
    return result;
}

static BOOL get_device_guid( EDataFlow flow, const char *dev_name, GUID *guid )
{
    WCHAR name[512];
    DWORD type, size = sizeof(*guid);
    HANDLE mutex;
    HKEY key = NULL;
    LSTATUS status;
    DWORD wait;
    BOOL ret = FALSE;
    int len;

    len = swprintf( name, ARRAY_SIZE(name), L"Software\\Wine\\Drivers\\%s\\devices\\%u,",
                    drvs.module_name, flow == eCapture );
    if (len < 0 || !MultiByteToWideChar(CP_UNIXCP, 0, dev_name, -1, name + len, ARRAY_SIZE(name) - len))
        return FALSE;
    /* Every process observes the same hotplug. Serialize the read/create/write
     * transaction, not just access to this process's name cache. */
    if (!(mutex = CreateMutexW(NULL, FALSE, L"Global\\wine_mmdevapi_device_guid"))) return FALSE;
    wait = WaitForSingleObject(mutex, INFINITE);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED)
    {
        CloseHandle(mutex);
        return FALSE;
    }
    status = RegCreateKeyExW( HKEY_CURRENT_USER, name, 0, NULL, 0,
                              KEY_READ | KEY_WRITE | KEY_WOW64_64KEY, NULL, &key, NULL);
    if (status)
    {
        ERR( "Failed to create key %s: %lu\n", debugstr_w(name), status );
        goto done;
    }
    status = RegQueryValueExW( key, L"guid", 0, &type, (BYTE *)guid, &size );
    if (status != ERROR_SUCCESS || type != REG_BINARY || size != sizeof(*guid))
    {
        if (FAILED(CoCreateGuid(guid)) ||
            RegSetValueExW(key, L"guid", 0, REG_BINARY, (BYTE *)guid, sizeof(*guid)))
            goto done;
    }
    ret = TRUE;
done:
    if (key) RegCloseKey(key);
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    if (!ret) return FALSE;
    EnterCriticalSection(&device_lock);
    if (!find_device_in_cache( guid )) add_device_to_cache( guid, dev_name, flow );
    LeaveCriticalSection(&device_lock);
    return TRUE;
}

static HRESULT MMDevPropStore_OpenPropKey(const GUID *guid, DWORD flow, HKEY *propkey)
{
    WCHAR buffer[39];
    LONG ret;
    HKEY key;
    StringFromGUID2(guid, buffer, 39);
    if ((ret = RegOpenKeyExW(flow == eRender ? key_render : key_capture, buffer, 0, KEY_READ|KEY_WRITE|KEY_WOW64_64KEY, &key)) != ERROR_SUCCESS)
    {
        WARN("Opening key %s failed with %lu\n", debugstr_w(buffer), ret);
        return E_FAIL;
    }
    ret = RegOpenKeyExW(key, L"Properties", 0, KEY_READ|KEY_WRITE|KEY_WOW64_64KEY, propkey);
    RegCloseKey(key);
    if (ret != ERROR_SUCCESS)
    {
        WARN("Opening key Properties failed with %lu\n", ret);
        return E_FAIL;
    }
    return S_OK;
}

static BOOL is_vector_vt(VARTYPE vt)
{
    return !!(vt & VT_VECTOR);
}

static unsigned int get_vt_elem_size(VARTYPE vt)
{
    switch (vt & VT_TYPEMASK)
    {
        case VT_BOOL:
            return sizeof(VARIANT_BOOL);

        case VT_CLSID:
            return sizeof(GUID);

        default:
            return 0;
    }
}

static BOOL is_valid_serialized_reg_prop(BYTE *data, DWORD data_size)
{
    struct reg_prop_serialized *reg_prop;
    unsigned int elem_size;

    if (data_size <= sizeof(*reg_prop))
        return FALSE;

    reg_prop = (struct reg_prop_serialized *)data;
    if (reg_prop->unk != WINE_REG_PROP_MAGIC)
        return FALSE;

    if (((reg_prop->vt & VT_TYPEMASK) > VT_CLSID))
        return FALSE;

    if (!!(reg_prop->vt & ~VT_TYPEMASK) && !is_vector_vt(reg_prop->vt))
        return FALSE;

    if (!reg_prop->elems || ((reg_prop->elems > 1) && !is_vector_vt(reg_prop->vt)))
        return FALSE;

    elem_size = get_vt_elem_size(reg_prop->vt);
    if (elem_size && (((elem_size * reg_prop->elems) + sizeof(*reg_prop)) > data_size))
        return FALSE;

    return TRUE;
}

static void deserialize_reg_prop(BYTE *data, DWORD data_size, PROPVARIANT *pv)
{
    struct reg_prop_serialized *reg_prop = (struct reg_prop_serialized *)data;
    unsigned int elems_size;

    switch (reg_prop->vt)
    {
        case VT_BOOL:
            pv->vt = reg_prop->vt;
            pv->boolVal = ((VARIANT_BOOL *)reg_prop->data)[0];
            break;

        case VT_BOOL | VT_VECTOR:
            pv->vt = reg_prop->vt;
            pv->cabool.cElems = reg_prop->elems;
            elems_size = sizeof(*pv->cabool.pElems) * reg_prop->elems;
            pv->cabool.pElems = CoTaskMemAlloc(elems_size);
            memcpy(pv->cabool.pElems, reg_prop->data, elems_size);
            break;

        case VT_CLSID:
            pv->vt = reg_prop->vt;
            pv->puuid = CoTaskMemAlloc(sizeof(*pv->puuid));
            *pv->puuid = ((GUID *)reg_prop->data)[0];
            break;

        case VT_CLSID | VT_VECTOR:
            pv->vt = reg_prop->vt;
            pv->cauuid.cElems = reg_prop->elems;
            elems_size = sizeof(*pv->cauuid.pElems) * reg_prop->elems;
            pv->cauuid.pElems = CoTaskMemAlloc(elems_size);
            memcpy(pv->cauuid.pElems, reg_prop->data, elems_size);
            break;

        default:
            break;
    }
}

static HRESULT serialize_reg_prop(HKEY reg_key, const WCHAR *prop_id, PROPVARIANT *pv)
{
    const struct reg_prop_serialized reg_prop_init = { pv->vt, WINE_REG_PROP_MAGIC };
    struct reg_prop_serialized *reg_prop = NULL;
    unsigned int size = sizeof(reg_prop_init);
    unsigned int elems_size = 0, elem_count = 1;
    void *elems_val = NULL;
    LONG ret;

    switch (pv->vt)
    {
        case VT_BOOL:
            elems_size = get_vt_elem_size(pv->vt);
            elems_val = &pv->boolVal;
            break;

        case VT_BOOL | VT_VECTOR:
            elem_count = pv->cabool.cElems;
            elems_size = elem_count * get_vt_elem_size(pv->vt);
            elems_val = pv->cabool.pElems;
            break;

        case VT_CLSID:
            elems_size = get_vt_elem_size(pv->vt);
            elems_val = pv->puuid;
            break;

        case VT_CLSID | VT_VECTOR:
            elem_count = pv->cauuid.cElems;
            elems_size = elem_count * get_vt_elem_size(pv->vt);
            elems_val = pv->cauuid.pElems;
            break;

        default:
            assert(0);
            break;
    }

    size += elems_size;
    if (!(reg_prop = malloc(size)))
        return E_OUTOFMEMORY;

    *reg_prop = reg_prop_init;
    reg_prop->elems = elem_count;
    memcpy(reg_prop->data, elems_val, elems_size);
    ret = RegSetValueExW(reg_key, prop_id, 0, REG_BINARY, (BYTE *)reg_prop, size);
    free(reg_prop);
    return !ret ? S_OK : E_FAIL;
}

static HRESULT MMDevice_GetPropValue(const GUID *devguid, DWORD flow, REFPROPERTYKEY key, PROPVARIANT *pv)
{
    WCHAR buffer[80];
    const GUID *id = &key->fmtid;
    DWORD type, size;
    HRESULT hr = S_OK;
    HKEY regkey;
    LONG ret;

    hr = MMDevPropStore_OpenPropKey(devguid, flow, &regkey);
    if (FAILED(hr))
        return hr;
    wsprintfW( buffer, propkey_formatW, id->Data1, id->Data2, id->Data3,
               id->Data4[0], id->Data4[1], id->Data4[2], id->Data4[3],
               id->Data4[4], id->Data4[5], id->Data4[6], id->Data4[7], key->pid );
    ret = RegGetValueW(regkey, NULL, buffer, RRF_RT_ANY, &type, NULL, &size);
    if (ret != ERROR_SUCCESS)
    {
        WARN("Reading %s returned %ld\n", debugstr_w(buffer), ret);
        RegCloseKey(regkey);
        pv->vt = VT_EMPTY;
        return S_OK;
    }

    switch (type)
    {
        case REG_SZ:
        {
            pv->vt = VT_LPWSTR;
            pv->pwszVal = CoTaskMemAlloc(size);
            if (!pv->pwszVal)
                hr = E_OUTOFMEMORY;
            else
                RegGetValueW(regkey, NULL, buffer, RRF_RT_REG_SZ, NULL, (BYTE*)pv->pwszVal, &size);
            break;
        }
        case REG_DWORD:
        {
            pv->vt = VT_UI4;
            RegGetValueW(regkey, NULL, buffer, RRF_RT_REG_DWORD, NULL, (BYTE*)&pv->ulVal, &size);
            break;
        }
        case REG_BINARY:
        {
            BYTE *data = CoTaskMemAlloc(size);

            if (!data)
            {
                hr = E_OUTOFMEMORY;
                break;
            }

            RegGetValueW(regkey, NULL, buffer, RRF_RT_REG_BINARY, NULL, data, &size);
            if (is_valid_serialized_reg_prop(data, size))
            {
                TRACE("do_deserialize().\n");
                deserialize_reg_prop(data, size, pv);
                CoTaskMemFree(data);
            }
            else
            {
                pv->vt = VT_BLOB;
                pv->blob.cbSize = size;
                pv->blob.pBlobData = data;
            }
            break;
        }
        default:
            ERR("Unknown/unhandled type: %lu\n", type);
            PropVariantClear(pv);
            break;
    }
    RegCloseKey(regkey);
    return hr;
}

static HRESULT MMDevice_SetPropValue(const GUID *devguid, DWORD flow, REFPROPERTYKEY key, REFPROPVARIANT pv)
{
    WCHAR buffer[80];
    const GUID *id = &key->fmtid;
    HRESULT hr;
    HKEY regkey;
    LONG ret;

    hr = MMDevPropStore_OpenPropKey(devguid, flow, &regkey);
    if (FAILED(hr))
        return hr;
    wsprintfW( buffer, propkey_formatW, id->Data1, id->Data2, id->Data3,
               id->Data4[0], id->Data4[1], id->Data4[2], id->Data4[3],
               id->Data4[4], id->Data4[5], id->Data4[6], id->Data4[7], key->pid );
    switch (pv->vt)
    {
        case VT_UI4:
        {
            ret = RegSetValueExW(regkey, buffer, 0, REG_DWORD, (const BYTE*)&pv->ulVal, sizeof(DWORD));
            break;
        }

        case VT_BOOL:
        case VT_BOOL | VT_VECTOR:
        case VT_CLSID:
        case VT_CLSID | VT_VECTOR:
        {
            hr = serialize_reg_prop(regkey, buffer, (PROPVARIANT *)pv);
            ret = 0;
            break;
        }

        case VT_BLOB:
        {
            ret = RegSetValueExW(regkey, buffer, 0, REG_BINARY, pv->blob.pBlobData, pv->blob.cbSize);
            TRACE("Blob %p %lu\n", pv->blob.pBlobData, pv->blob.cbSize);

            break;
        }
        case VT_LPWSTR:
        {
            ret = RegSetValueExW(regkey, buffer, 0, REG_SZ, (const BYTE*)pv->pwszVal, sizeof(WCHAR)*(1+lstrlenW(pv->pwszVal)));
            break;
        }
        default:
            ret = 0;
            FIXME("Unhandled type %u\n", pv->vt);
            hr = E_INVALIDARG;
            break;
    }
    RegCloseKey(regkey);
    TRACE("Writing %s returned %lu\n", debugstr_w(buffer), ret);
    return ret ? HRESULT_FROM_WIN32(ret) : hr;
}

/* pv will be overwritten, make sure it doesn't have allocated memory before. */
/* On return it will be valid (or empty). */
static HRESULT get_driver_prop_value(GUID *id, const PROPERTYKEY *prop, PROPVARIANT *pv)
{
    struct get_prop_value_params params;
    char *dev_name;
    unsigned int size = 0;

    TRACE("%s, (%s,%lu)\n", wine_dbgstr_guid(id), wine_dbgstr_guid(&prop->fmtid), prop->pid);

    if (!get_device_name_from_guid(id, &dev_name, &params.flow))
        return E_FAIL;

    params.device      = dev_name;
    params.guid        = id;
    params.prop        = prop;
    params.value       = pv;
    params.buffer      = NULL;
    params.buffer_size = &size;

    while (1) {
        __wine_unix_call(drvs.module_unixlib, get_prop_value, &params);

        if (params.result != E_NOT_SUFFICIENT_BUFFER)
            break;

        CoTaskMemFree(params.buffer);
        params.buffer = CoTaskMemAlloc(*params.buffer_size);
        if (!params.buffer) {
            free(dev_name);
            return E_OUTOFMEMORY;
        }
    }

    if (FAILED(params.result)) {
        CoTaskMemFree(params.buffer);
        PropVariantInit(pv);
    }

    free(dev_name);
    return params.result;
}

static HRESULT set_get_driver_prop_value(GUID *id, const EDataFlow flow, const PROPERTYKEY *prop, PROPVARIANT *pv)
{
    HRESULT hr = get_driver_prop_value(id, prop, pv);

    if (SUCCEEDED(hr)) hr = MMDevice_SetPropValue(id, flow, prop, pv);
    return hr;
}

static HRESULT set_driver_prop_value(GUID *id, const EDataFlow flow, const PROPERTYKEY *prop)
{
    PROPVARIANT pv;
    HRESULT hr;

    PropVariantInit(&pv);
    hr = set_get_driver_prop_value(id, flow, prop, &pv);

    PropVariantClear(&pv);
    return hr;
}

struct product_name_overrides
{
    const WCHAR *id;
    const WCHAR *product;
};

static const struct product_name_overrides product_name_overrides[] =
{
    /* Sony controllers */
    { .id = L"VID_054C&PID_0CE6", .product = L"DualSense Wireless Controller" },
    { .id = L"VID_054C&PID_0DF2", .product = L"DualSense Wireless Controller" },
};

static const WCHAR *find_product_name_override(const WCHAR *device_id)
{
    const WCHAR *match_id = wcschr( device_id, '\\' ) + 1;
    DWORD i;

    for (i = 0; i < ARRAY_SIZE(product_name_overrides); ++i)
        if (!wcsnicmp( product_name_overrides[i].id, match_id, 17 ))
            return product_name_overrides[i].product;

    return NULL;
}

/* len of SWD\MMDEVAPI\{0.0.x.00000000}.{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx} + nul */
#define DEVICE_ID_LEN 69
#define FRIENDLY_NAME_MAX 200

static const PROPERTYKEY devicepath_key = {
    {0xb3f8fa53, 0x0004, 0x438e, {0x90, 0x03, 0x51, 0xa4, 0x6e, 0x13, 0x9b, 0xfc}}, 2
};
static const GUID AudioEndpoint_ClassGUID = { 0xc166523c, 0xfe0c, 0x4a94, { 0xa5, 0x86, 0xf1, 0xa8, 0x0c, 0xfb, 0xbf, 0x3e } };
static const GUID MEDIA_ClassGUID = { 0x4d36e96c, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };

/* Registration belongs to the prefix, not to an individual audio client. */
static HANDLE lock_endpoint_registration(void)
{
    HANDLE mutex;
    DWORD status;

    if (!(mutex = CreateMutexW(NULL, FALSE, L"Global\\wine_mmdevapi_registration"))) return NULL;
    status = WaitForSingleObject(mutex, INFINITE);
    if (status == WAIT_OBJECT_0 || status == WAIT_ABANDONED) return mutex;
    CloseHandle(mutex);
    return NULL;
}

static void unlock_endpoint_registration(HANDLE mutex)
{
    ReleaseMutex(mutex);
    CloseHandle(mutex);
}

/* Only remove the synthetic registrations owned by this endpoint. The
 * MMDevice and its persistent GUID survive removal for existing clients. */
static BOOL unregister_endpoint_device(HDEVINFO set, const WCHAR *name, const GUID *class)
{
    SP_DEVINFO_DATA data = {.cbSize = sizeof(data)};

    if (!SetupDiOpenDeviceInfoW(set, name, NULL, 0, &data))
        return GetLastError() == ERROR_NO_SUCH_DEVINST;
    if (!IsEqualGUID(&data.ClassGuid, class)) return TRUE;
    return SetupDiRemoveDevice(set, &data);
}

static BOOL MMDevice_Unregister(MMDevice *device, BOOL endpoint)
{
    WCHAR name[DEVICE_ID_LEN], guid[39];
    const WCHAR *path;
    HDEVINFO set;
    BOOL ret = TRUE;

    if ((set = SetupDiCreateDeviceInfoList(NULL, NULL)) == INVALID_HANDLE_VALUE) return FALSE;
    if (endpoint)
    {
        StringFromGUID2(&device->devguid, guid, ARRAY_SIZE(guid));
        swprintf(name, ARRAY_SIZE(name), L"SWD\\MMDEVAPI\\{0.0.%u.00000000}.%s", device->flow, guid);
        ret = unregister_endpoint_device(set, name, &AudioEndpoint_ClassGUID);
    }
    if (device->device_path.vt == VT_LPWSTR && (path = wcsstr(device->device_path.pwszVal, L"USB\\VID_")))
        ret = unregister_endpoint_device(set, path, &MEDIA_ClassGUID) && ret;
    SetupDiDestroyDeviceInfoList(set);
    return ret;
}

static BOOL endpoint_registration_exists(const WCHAR *name, const GUID *class)
{
    WCHAR actual[39], expected[39];
    DWORD size = sizeof(actual);
    HKEY root, key;
    BOOL exists = FALSE;

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"System\\CurrentControlSet\\Enum", 0, KEY_READ, &root))
        return FALSE;
    if (!RegOpenKeyExW(root, name, 0, KEY_READ, &key))
    {
        StringFromGUID2(class, expected, ARRAY_SIZE(expected));
        exists = !RegGetValueW(key, NULL, L"ClassGUID", RRF_RT_REG_SZ, NULL, actual, &size) &&
                 !wcsicmp(actual, expected);
        RegCloseKey(key);
    }
    RegCloseKey(root);
    return exists;
}

static BOOL MMDevice_IsRegistered(MMDevice *device)
{
    WCHAR name[DEVICE_ID_LEN], guid[39];
    const WCHAR *path;

    StringFromGUID2(&device->devguid, guid, ARRAY_SIZE(guid));
    swprintf(name, ARRAY_SIZE(name), L"SWD\\MMDEVAPI\\{0.0.%u.00000000}.%s", device->flow, guid);
    if (!endpoint_registration_exists(name, &AudioEndpoint_ClassGUID)) return FALSE;
    if (device->device_path.vt == VT_LPWSTR && (path = wcsstr(device->device_path.pwszVal, L"USB\\VID_")))
        return endpoint_registration_exists(path, &MEDIA_ClassGUID);
    return TRUE;
}

/* Create fake entries for an AudioEndpoint driver even though we are not actually one. */
/* Fix DualSense Wireless Controller haptic detection for some. */
/* This is way less code than even a skeleton pnp driver, not to mention the difficulty of setting friendly name */
/* from within ntoskrnl. */
static BOOL MMDevice_Register(const WCHAR *instguid, const WCHAR *friendly_name, const WCHAR *device_iname, const WCHAR *device_path, const GUID *container_id, EDataFlow flow)
{
    static const WCHAR ControlClass[] = L"System\\CurrentControlSet\\Control\\Class";
    static const WCHAR AudioEndpoint_Class[] = L"AudioEndpoint";

    static const WCHAR MEDIA_Class[] = L"MEDIA";

    HDEVINFO device_set;
    SP_DEVINFO_DATA device_info_data;
    SP_DEVICE_INTERFACE_DATA device_interface_data;
    BOOL success = TRUE;

    // TODO move to wine.inf?
    {
        /* len of ControlClass + '\\' + guidstr */
        WCHAR buf[78];
        WCHAR guidstr[39];
        HKEY key;

        StringFromGUID2(&AudioEndpoint_ClassGUID, guidstr, 39);
        _wcslwr(guidstr);
        lstrcpyW(buf, ControlClass);
        lstrcatW(buf, L"\\");
        lstrcatW(buf, guidstr);
        if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, buf, 0, NULL, REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, NULL, &key, NULL) == ERROR_SUCCESS)
        {
            /* setupapi uses this to set other things later. */
            RegSetValueExW(key, L"Class", 0, REG_SZ, (LPBYTE)AudioEndpoint_Class, ARRAY_SIZE(AudioEndpoint_Class) * sizeof(WCHAR));
            RegCloseKey(key);
        }

        StringFromGUID2(&MEDIA_ClassGUID, guidstr, 39);
        _wcslwr(guidstr);
        lstrcpyW(buf, ControlClass);
        lstrcatW(buf, L"\\");
        lstrcatW(buf, guidstr);
        if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, buf, 0, NULL, REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, NULL, &key, NULL) == ERROR_SUCCESS)
        {
            /* setupapi uses this to set other things later. */
            RegSetValueExW(key, L"Class", 0, REG_SZ, (LPBYTE)MEDIA_Class, ARRAY_SIZE(MEDIA_Class) * sizeof(WCHAR));
            RegCloseKey(key);
        }
    }

    /* pretend to be pnp */
    if ((device_set = SetupDiCreateDeviceInfoList(NULL, NULL)) != INVALID_HANDLE_VALUE)
    {
        WCHAR device_name[DEVICE_ID_LEN];

        if (swprintf(device_name, ARRAY_SIZE(device_name), L"SWD\\MMDEVAPI\\{0.0.%u.00000000}.%s", flow, instguid) != -1)
        {
            memset(&device_info_data, 0, sizeof(device_info_data));
            device_info_data.cbSize = sizeof(device_info_data);

            if (
                SetupDiCreateDeviceInfoW(device_set, device_name, &AudioEndpoint_ClassGUID, device_name, NULL, 0, &device_info_data) ||
                (
                    GetLastError() == ERROR_DEVINST_ALREADY_EXISTS &&
                    SetupDiOpenDeviceInfoW(device_set, device_name, NULL, 0, &device_info_data)
                )
            )
            {
                if (!SetupDiRegisterDeviceInfo(device_set, &device_info_data, 0, NULL, NULL, NULL)) success = FALSE;

                {
                    HKEY key;
                    key = SetupDiOpenDevRegKey(device_set, &device_info_data, DICS_FLAG_GLOBAL, 0, DIREG_DRV, 0);
                    if (key == INVALID_HANDLE_VALUE)
                        key = SetupDiCreateDevRegKeyW(device_set, &device_info_data, DICS_FLAG_GLOBAL, 0, DIREG_DRV, NULL, NULL);

                    if (key != INVALID_HANDLE_VALUE)
                        RegCloseKey(key);
                    else
                        WARN("SetupDiOpenDevRegKey and SetupDiCreateDevRegKeyW failed.");
                }

                {
                    WCHAR buf[39];
                    if (StringFromGUID2(container_id, buf, 39))
                    {
                        _wcslwr(buf);
                        TRACE("Container id: %S\n", buf);
                        if (!SetupDiSetDeviceRegistryPropertyW(device_set, &device_info_data, SPDRP_BASE_CONTAINERID, (BYTE *)buf, 39 * sizeof(WCHAR)))
                        {
                            WARN("Set container id failed: 0x%lu\n", GetLastError());
                            success = FALSE;
                        }
                    }
                    else
                        WARN("StringFromGUID2 failed.\n");
                }

                if (!SetupDiSetDeviceRegistryPropertyW(device_set, &device_info_data, SPDRP_FRIENDLYNAME, (BYTE *)friendly_name, (wcslen(friendly_name) + 1) * sizeof(WCHAR)))
                {
                    WARN("Set friendly name failed: 0x%lu\n", GetLastError());
                    success = FALSE;
                }

                memset(&device_interface_data, 0, sizeof(device_interface_data));
                device_interface_data.cbSize = sizeof(device_interface_data);

                if (!SetupDiCreateDeviceInterfaceW(device_set, &device_info_data, flow == eRender ? &DEVINTERFACE_AUDIO_RENDER : &DEVINTERFACE_AUDIO_CAPTURE, NULL, 0, &device_interface_data))
                {
                    WARN("SetupDiCreateDeviceInterfaceW failed.");
                    success = FALSE;
                }
            }
            else
            {
                WARN("SetupDiCreateDeviceInfoW failed.");
                success = FALSE;
            }
        }
        else
            WARN("swprintf failed.");

        // HACK on top of hack, create entries that MHWilds expects.
        if (device_path) {
            device_path = wcsstr(device_path, L"USB\\VID_");
            if (device_path) {
                memset(&device_info_data, 0, sizeof(device_info_data));
                device_info_data.cbSize = sizeof(device_info_data);

                if (
                    SetupDiCreateDeviceInfoW(device_set, device_path, &MEDIA_ClassGUID, device_path, NULL, 0, &device_info_data) ||
                    (
                        GetLastError() == ERROR_DEVINST_ALREADY_EXISTS &&
                        SetupDiOpenDeviceInfoW(device_set, device_path, NULL, 0, &device_info_data)
                    )
                )
                {
                    if (!SetupDiRegisterDeviceInfo(device_set, &device_info_data, 0, NULL, NULL, NULL)) success = FALSE;

                    {
                        HKEY key;
                        key = SetupDiOpenDevRegKey(device_set, &device_info_data, DICS_FLAG_GLOBAL, 0, DIREG_DRV, 0);
                        if (key == INVALID_HANDLE_VALUE)
                            key = SetupDiCreateDevRegKeyW(device_set, &device_info_data, DICS_FLAG_GLOBAL, 0, DIREG_DRV, NULL, NULL);

                        if (key != INVALID_HANDLE_VALUE)
                            RegCloseKey(key);
                        else
                            WARN("SetupDiOpenDevRegKey and SetupDiCreateDevRegKeyW failed.");
                    }

                    {
                        WCHAR buf[39];
                        if (StringFromGUID2(container_id, buf, 39))
                        {
                            _wcslwr(buf);
                            TRACE("Container id: %S\n", buf);
                            if (!SetupDiSetDeviceRegistryPropertyW(device_set, &device_info_data, SPDRP_BASE_CONTAINERID, (BYTE *)buf, ARRAY_SIZE(buf) * sizeof(WCHAR)))
                            {
                                WARN("Set container id failed: 0x%lu\n", GetLastError());
                                success = FALSE;
                            }
                        }
                        else
                            WARN("StringFromGUID2 failed.\n");
                    }

                    if (!SetupDiSetDeviceRegistryPropertyW(device_set, &device_info_data, SPDRP_FRIENDLYNAME, (BYTE *)device_iname, (wcslen(device_iname) + 1) * sizeof(WCHAR)))
                    {
                        WARN("Set friendly name failed: 0x%lu\n", GetLastError());
                        success = FALSE;
                    }

                    {
                        WCHAR buf[23];
                        memcpy(buf, device_path, 21 * sizeof(WCHAR)); // len of USB\VID_XXXX&PID_XXXX
                        buf[22] = buf[21] = 0;
                        if (!SetupDiSetDeviceRegistryPropertyW(device_set, &device_info_data, SPDRP_HARDWAREID, (BYTE *)buf, ARRAY_SIZE(buf) * sizeof(WCHAR)))
                        {
                            WARN("Set hardware id failed: 0x%lu\n", GetLastError());
                            success = FALSE;
                        }
                    }

                    memset(&device_interface_data, 0, sizeof(device_interface_data));
                    device_interface_data.cbSize = sizeof(device_interface_data);

                    if (!SetupDiCreateDeviceInterfaceW(device_set, &device_info_data, &AM_KSCATEGORY_AUDIO, NULL, 0, &device_interface_data))
                    {
                        WARN("SetupDiCreateDeviceInterfaceW failed.");
                        success = FALSE;
                    }
                }
                else
                {
                    WARN("SetupDiCreateDeviceInfoW failed.");
                    success = FALSE;
                }
            }
        }

        SetupDiDestroyDeviceInfoList(device_set);
    }
    else
    {
        WARN("SetupDiCreateDeviceInfoList failed.");
        success = FALSE;
    }
    return success;
}

/* Creates or updates the state of a device
 * If GUID is null, a random guid will be assigned
 * and the device will be created
 */
static MMDevice *MMDevice_Create(const WCHAR *name, GUID *id, EDataFlow flow, DWORD state, BOOL setdefault,
                                  BOOL reconcile)
{
    HKEY key = NULL, root;
    MMDevice *device, *cur = NULL;
    WCHAR guidstr[39];
    PROPVARIANT device_path, container_id;
    WCHAR friendly_name[FRIENDLY_NAME_MAX];
    WCHAR *display;
    const WCHAR *device_iname;
    const WCHAR *device_desc = flow == eRender ? L"Speakers" : L"Microphone";
    const WCHAR *friendly_name_fmt = L"%ls (%ls)";
    HANDLE registration_mutex = NULL;
    BOOL registered, created = FALSE;
    HRESULT property_hr = E_FAIL, hr;

    static const PROPERTYKEY deviceinterface_key = {
        {0x233164c8, 0x1b2c, 0x4c7d, {0xbc, 0x68, 0xb6, 0x71, 0x68, 0x7a, 0x25, 0x67}}, 1
    };

    PropVariantInit(&device_path);
    PropVariantInit(&container_id);

    if (!(display = wcsdup(name))) return NULL;
    EnterCriticalSection(&device_lock);
    LIST_FOR_EACH_ENTRY(device, &device_list, MMDevice, entry)
    {
        if (device->flow == flow && IsEqualGUID(&device->devguid, id)){
            cur = device;
            break;
        }
    }

    if(!cur){
        /* No device found, allocate new one */
        cur = calloc(1, sizeof(*cur));
        if (!cur)
        {
            LeaveCriticalSection(&device_lock);
            free(display);
            return NULL;
        }

        cur->IMMDevice_iface.lpVtbl = &MMDeviceVtbl;
        cur->IMMEndpoint_iface.lpVtbl = &MMEndpointVtbl;
        cur->flow = flow;
        cur->devguid = *id;

        created = TRUE;
    }

    LeaveCriticalSection(&device_lock);
    device_iname = display;
    swprintf(friendly_name, FRIENDLY_NAME_MAX, friendly_name_fmt, device_desc, device_iname);

    StringFromGUID2(&cur->devguid, guidstr, ARRAY_SIZE(guidstr));

    if (drvs.endpoint_notifications && !reconcile)
    {
        PROPVARIANT owner = {VT_EMPTY};

        /* Initial discovery may already be stale in another process. Only
         * the serialized live snapshot publishes shared endpoint properties
         * and PnP presence, including remembered inactive registrations. */
        PropVariantClear(&cur->device_path);
        PropVariantClear(&cur->container_id);
        MMDevice_GetPropValue(id, flow, &devicepath_key, &cur->device_path);
        MMDevice_GetPropValue(id, flow, (const PROPERTYKEY *)&DEVPKEY_Device_ContainerId, &cur->container_id);
        cur->pnp_present = state == DEVICE_STATE_ACTIVE;
        if (SUCCEEDED(MMDevice_GetPropValue(id, flow, (const PROPERTYKEY *)&DEVPKEY_Device_Driver, &owner)) &&
            owner.vt == VT_LPWSTR && !wcsicmp(owner.pwszVal, drvs.module_name))
            cur->pnp_present = TRUE;
        PropVariantClear(&owner);
        goto publish;
    }
    if (drvs.endpoint_notifications)
    {
        cur->pnp_present = FALSE;
        if (!(registration_mutex = lock_endpoint_registration())) goto failed;
    }

    if (flow == eRender)
        root = key_render;
    else
        root = key_capture;

    if (RegCreateKeyExW(root, guidstr, 0, NULL, 0, KEY_WRITE|KEY_READ|KEY_WOW64_64KEY, NULL, &key, NULL) == ERROR_SUCCESS)
    {
        HKEY keyprop;
        if (!RegCreateKeyExW(key, L"Properties", 0, NULL, 0, KEY_WRITE|KEY_READ|KEY_WOW64_64KEY, NULL, &keyprop, NULL))
        {
            PROPVARIANT pv;

            property_hr = S_OK;
            hr = set_get_driver_prop_value(id, flow, &devicepath_key, &device_path);
            if (FAILED(hr)) property_hr = hr;
            else if (device_path.vt == VT_LPWSTR)
            {
                const WCHAR *override;
                if ((override = find_product_name_override(device_path.pwszVal)))
                {
                    device_iname = override;
                    swprintf(friendly_name, FRIENDLY_NAME_MAX, friendly_name_fmt, device_desc, device_iname);
                }
            }

            pv.vt = VT_LPWSTR;

            pv.pwszVal = friendly_name;
            if (FAILED(hr = MMDevice_SetPropValue(id, flow, (const PROPERTYKEY*)&DEVPKEY_Device_FriendlyName, &pv)))
                property_hr = hr;

            pv.pwszVal = (LPWSTR)device_iname;
            if (FAILED(hr = MMDevice_SetPropValue(id, flow, (const PROPERTYKEY*)&DEVPKEY_DeviceInterface_FriendlyName, &pv)))
                property_hr = hr;

            pv.pwszVal = (LPWSTR)device_desc;
            if (FAILED(hr = MMDevice_SetPropValue(id, flow, (const PROPERTYKEY*)&DEVPKEY_Device_DeviceDesc, &pv)))
                property_hr = hr;

            pv.pwszVal = guidstr;
            if (FAILED(hr = MMDevice_SetPropValue(id, flow, &deviceinterface_key, &pv))) property_hr = hr;

            if (FAILED(hr = set_get_driver_prop_value(id, flow, (const PROPERTYKEY*)&DEVPKEY_Device_ContainerId, &container_id)))
            {
                property_hr = hr;
                if (state == DEVICE_STATE_ACTIVE) WARN("Failed to get and set container id\n");
            }

            if (FAILED(set_driver_prop_value(id, flow, &PKEY_AudioEndpoint_FormFactor)))
            {
                pv.vt = VT_UI4;
                pv.ulVal = (flow == eCapture) ? Microphone : Speakers;

                MMDevice_SetPropValue(id, flow, &PKEY_AudioEndpoint_FormFactor, &pv);
            }

            if (flow != eCapture)
            {
                PROPVARIANT pv2;

                PropVariantInit(&pv2);

                /* make read-write by not overwriting if already set */
                if (FAILED(MMDevice_GetPropValue(id, flow, &PKEY_AudioEndpoint_PhysicalSpeakers, &pv2)) || pv2.vt != VT_UI4)
                    set_driver_prop_value(id, flow, &PKEY_AudioEndpoint_PhysicalSpeakers);

                PropVariantClear(&pv2);
            }

            pv.vt = VT_LPWSTR;
            pv.pwszVal = drvs.module_name;

            MMDevice_SetPropValue(id, flow, (const PROPERTYKEY*)&DEVPKEY_Device_Driver, &pv);

            RegCloseKey(keyprop);
        }
    }

    if (drvs.endpoint_notifications && FAILED(property_hr)) goto failed;
    if (drvs.endpoint_notifications && cur->device_path.vt == VT_LPWSTR &&
        (device_path.vt != VT_LPWSTR || wcscmp(cur->device_path.pwszVal, device_path.pwszVal)))
        if (!MMDevice_Unregister(cur, FALSE)) goto failed;
    registered = MMDevice_Register(guidstr, friendly_name, device_iname,
        device_path.vt == VT_LPWSTR ? device_path.pwszVal : NULL,
        container_id.vt == VT_CLSID ? container_id.puuid : &GUID_NULL,
        flow);
    if (!registered && drvs.endpoint_notifications) goto failed;
    if (key)
    {
        LONG ret = RegSetValueExW(key, L"DeviceState", 0, REG_DWORD, (const BYTE *)&state, sizeof(state));

        if (ret && drvs.endpoint_notifications) goto failed;
        RegCloseKey(key);
        key = NULL;
    }
    PropVariantClear(&cur->device_path);
    PropVariantClear(&cur->container_id);
    cur->device_path = device_path;
    cur->container_id = container_id;
    cur->pnp_present = TRUE;
    if (registration_mutex) unlock_endpoint_registration(registration_mutex);

publish:
    EnterCriticalSection(&device_lock);
    free(cur->drv_id);
    cur->drv_id = display;
    WriteRelease((LONG *)&cur->state, state);
    if (created) list_add_tail(&device_list, &cur->entry);
    if (setdefault)
    {
        if (flow == eRender)
            MMDevice_def_play = cur;
        else
            MMDevice_def_rec = cur;
    }
    LeaveCriticalSection(&device_lock);
    return cur;

failed:
    if (key) RegCloseKey(key);
    PropVariantClear(&device_path);
    PropVariantClear(&container_id);
    if (registration_mutex) unlock_endpoint_registration(registration_mutex);
    if (created) free(cur);
    free(display);
    return NULL;
}

HRESULT load_devices_from_reg(void)
{
    DWORD i = 0;
    HKEY root, cur;
    LONG ret;
    DWORD curflow;

    ret = RegCreateKeyExW(HKEY_LOCAL_MACHINE,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio", 0, NULL, 0,
            KEY_WRITE|KEY_READ|KEY_WOW64_64KEY, NULL, &root, NULL);
    if (ret == ERROR_SUCCESS)
        ret = RegCreateKeyExW(root, L"Capture", 0, NULL, 0, KEY_READ|KEY_WRITE|KEY_WOW64_64KEY, NULL, &key_capture, NULL);
    if (ret == ERROR_SUCCESS)
        ret = RegCreateKeyExW(root, L"Render", 0, NULL, 0, KEY_READ|KEY_WRITE|KEY_WOW64_64KEY, NULL, &key_render, NULL);
    RegCloseKey(root);
    cur = key_capture;
    curflow = eCapture;
    if (ret != ERROR_SUCCESS)
    {
        RegCloseKey(key_capture);
        key_render = key_capture = NULL;
        WARN("Couldn't create key: %lu\n", ret);
        return E_FAIL;
    }

    do {
        WCHAR guidvalue[39];
        GUID guid;
        DWORD len;
        PROPVARIANT pv = { VT_EMPTY };

        len = ARRAY_SIZE(guidvalue);
        ret = RegEnumKeyExW(cur, i++, guidvalue, &len, NULL, NULL, NULL, NULL);
        if (ret == ERROR_NO_MORE_ITEMS)
        {
            if (cur == key_capture)
            {
                cur = key_render;
                curflow = eRender;
                i = 0;
                continue;
            }
            break;
        }
        if (ret != ERROR_SUCCESS)
            continue;
        if (SUCCEEDED(CLSIDFromString(guidvalue, &guid))
            && SUCCEEDED(MMDevice_GetPropValue(&guid, curflow, (const PROPERTYKEY*)&DEVPKEY_DeviceInterface_FriendlyName, &pv))
            && pv.vt == VT_LPWSTR)
        {
            MMDevice_Create(pv.pwszVal, &guid, curflow,
                    DEVICE_STATE_NOTPRESENT, FALSE, FALSE);
            CoTaskMemFree(pv.pwszVal);
        }
    } while (1);

    return S_OK;
}

static HRESULT set_format(MMDevice *dev)
{
    HRESULT hr;
    IAudioClient *client;
    WAVEFORMATEX *fmt;
    WAVEFORMATEXTENSIBLE *fmtex;
    PROPVARIANT pv = { VT_EMPTY };

    hr = AudioClient_Create(&dev->devguid, &dev->IMMDevice_iface, &client);
    if(FAILED(hr))
        return hr;

    hr = IAudioClient_GetMixFormat(client, &fmt);
    if(FAILED(hr)){
        IAudioClient_Release(client);
        return hr;
    }

    IAudioClient_Release(client);

    /* for most devices, native Windows only allows PCM formats for
     * DeviceFormat. GetMixFormat often returns float. */
    if(fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE){
        fmtex = (WAVEFORMATEXTENSIBLE *)fmt;
        if(IsEqualGUID(&fmtex->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)){
            fmt->wBitsPerSample = 16;
            fmt->nBlockAlign = fmt->wBitsPerSample * fmt->nChannels / 8;
            fmt->nAvgBytesPerSec = fmt->nSamplesPerSec * fmt->nBlockAlign;
            fmtex->SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
            fmtex->Samples.wValidBitsPerSample = fmt->wBitsPerSample;
        }
    }else if(fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT){
        fmt->wFormatTag = WAVE_FORMAT_PCM;
        fmt->wBitsPerSample = 16;
        fmt->nBlockAlign = fmt->wBitsPerSample * fmt->nChannels / 8;
        fmt->nAvgBytesPerSec = fmt->nSamplesPerSec * fmt->nBlockAlign;
    }

    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(WAVEFORMATEX) + fmt->cbSize;
    pv.blob.pBlobData = (BYTE*)fmt;
    MMDevice_SetPropValue(&dev->devguid, dev->flow,
            &PKEY_AudioEngine_DeviceFormat, &pv);
    MMDevice_SetPropValue(&dev->devguid, dev->flow,
            &PKEY_AudioEngine_OEMFormat, &pv);
    CoTaskMemFree(fmt);

    return S_OK;
}

static HRESULT get_driver_endpoints(EDataFlow flow, struct get_endpoint_ids_params *params)
{
    unsigned int size;

    memset(params, 0, sizeof(*params));
    params->flow = flow;
    params->size = 1024;
    do {
        free(params->endpoints);
        if (!(params->endpoints = malloc(size = params->size))) return E_OUTOFMEMORY;
        if (__wine_unix_call(drvs.module_unixlib, get_endpoint_ids, params)) return E_FAIL;
        if (params->result == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) && params->size <= size)
            return E_UNEXPECTED;
    } while (params->result == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
    return params->result;
}

HRESULT load_driver_devices(EDataFlow flow)
{
    struct get_endpoint_ids_params params;
    HRESULT hr;
    UINT i;

    if (FAILED(hr = get_driver_endpoints(flow, &params)))
        goto end;

    for (i = 0; i < params.num; i++) {
        GUID guid;
        MMDevice *dev;
        const WCHAR *name = (WCHAR *)((char *)params.endpoints + params.endpoints[i].name);
        const char *dev_name = (char *)params.endpoints + params.endpoints[i].device;

        if (!get_device_guid(flow, dev_name, &guid)) continue;

        dev = MMDevice_Create(name, &guid, flow, DEVICE_STATE_ACTIVE, params.default_idx == i, FALSE);
        if (dev && !drvs.endpoint_notifications) set_format(dev);
    }

end:
    free(params.endpoints);

    return hr;
}

static void MMDevice_Destroy(MMDevice *This)
{
    TRACE("Freeing %s\n", debugstr_w(This->drv_id));
    list_remove(&This->entry);
    free(This->drv_id);
    PropVariantClear(&This->device_path);
    PropVariantClear(&This->container_id);
    free(This);
}

static inline MMDevice *impl_from_IMMDevice(IMMDevice *iface)
{
    return CONTAINING_RECORD(iface, MMDevice, IMMDevice_iface);
}

static HRESULT WINAPI MMDevice_QueryInterface(IMMDevice *iface, REFIID riid, void **ppv)
{
    MMDevice *This = impl_from_IMMDevice(iface);
    TRACE("(%p)->(%s,%p)\n", iface, debugstr_guid(riid), ppv);

    if (!ppv)
        return E_POINTER;
    *ppv = NULL;
    if (IsEqualIID(riid, &IID_IUnknown)
        || IsEqualIID(riid, &IID_IMMDevice))
        *ppv = &This->IMMDevice_iface;
    else if (IsEqualIID(riid, &IID_IMMEndpoint))
        *ppv = &This->IMMEndpoint_iface;
    if (*ppv)
    {
        IUnknown_AddRef((IUnknown*)*ppv);
        return S_OK;
    }
    WARN("Unknown interface %s\n", debugstr_guid(riid));
    return E_NOINTERFACE;
}

static ULONG WINAPI MMDevice_AddRef(IMMDevice *iface)
{
    MMDevice *This = impl_from_IMMDevice(iface);
    LONG ref;

    ref = InterlockedIncrement(&This->ref);
    endpoint_notifications_addref();
    TRACE("Refcount now %li\n", ref);
    return ref;
}

static ULONG WINAPI MMDevice_Release(IMMDevice *iface)
{
    MMDevice *This = impl_from_IMMDevice(iface);
    LONG ref;

    ref = InterlockedDecrement(&This->ref);
    endpoint_notifications_release();
    TRACE("Refcount now %li\n", ref);
    return ref;
}

static HRESULT WINAPI MMDevice_Activate(IMMDevice *iface, REFIID riid, DWORD clsctx, PROPVARIANT *params, void **ppv)
{
    HRESULT hr = E_NOINTERFACE;
    MMDevice *This = impl_from_IMMDevice(iface);

    TRACE("(%p)->(%s, %lx, %p, %p)\n", iface, debugstr_guid(riid), clsctx, params, ppv);

    if (!ppv)
        return E_POINTER;

    if (IsEqualIID(riid, &IID_IAudioClient) ||
            IsEqualIID(riid, &IID_IAudioClient2) ||
            IsEqualIID(riid, &IID_IAudioClient3)){
        hr = AudioClient_Create(&This->devguid, iface, (IAudioClient**)ppv);
    }else if (IsEqualIID(riid, &IID_IAudioEndpointVolume) ||
            IsEqualIID(riid, &IID_IAudioEndpointVolumeEx))
        hr = AudioEndpointVolume_Create(This, (IAudioEndpointVolumeEx**)ppv);
    else if (IsEqualIID(riid, &IID_IAudioSessionManager)
             || IsEqualIID(riid, &IID_IAudioSessionManager2))
    {
        hr = AudioSessionManager_Create(iface, (IAudioSessionManager2**)ppv);
    }
    else if (IsEqualIID(riid, &IID_IBaseFilter))
    {
        if (This->flow == eRender)
            hr = CoCreateInstance(&CLSID_DSoundRender, NULL, clsctx, riid, ppv);
        else
            ERR("Not supported for recording?\n");
        if (SUCCEEDED(hr))
        {
            IPersistPropertyBag *ppb;
            hr = IUnknown_QueryInterface((IUnknown*)*ppv, &IID_IPersistPropertyBag, (void **)&ppb);
            if (SUCCEEDED(hr))
            {
                /* ::Load cannot assume the interface stays alive after the function returns,
                 * so just create the interface on the stack, saves a lot of complicated code */
                IPropertyBagImpl bag = { { &PB_Vtbl } };
                bag.devguid = This->devguid;
                hr = IPersistPropertyBag_Load(ppb, &bag.IPropertyBag_iface, NULL);
                IPersistPropertyBag_Release(ppb);
                if (FAILED(hr))
                    IBaseFilter_Release((IBaseFilter*)*ppv);
            }
            else
            {
                FIXME("Wine doesn't support IPersistPropertyBag on DSoundRender yet, ignoring..\n");
                hr = S_OK;
            }
        }
    }
    else if (IsEqualIID(riid, &IID_IDeviceTopology))
    {
        hr = DeviceTopology_Create(iface, (IDeviceTopology**)ppv);
    }
    else if (IsEqualIID(riid, &IID_IDirectSound)
             || IsEqualIID(riid, &IID_IDirectSound8))
    {
        if (This->flow == eRender)
            hr = CoCreateInstance(&CLSID_DirectSound8, NULL, clsctx, riid, ppv);
        if (SUCCEEDED(hr))
        {
            hr = IDirectSound_Initialize((IDirectSound*)*ppv, &This->devguid);
            if (FAILED(hr))
                IDirectSound_Release((IDirectSound*)*ppv);
        }
    }
    else if (IsEqualIID(riid, &IID_IDirectSoundCapture))
    {
        if (This->flow == eCapture)
            hr = CoCreateInstance(&CLSID_DirectSoundCapture8, NULL, clsctx, riid, ppv);
        if (SUCCEEDED(hr))
        {
            hr = IDirectSoundCapture_Initialize((IDirectSoundCapture*)*ppv, &This->devguid);
            if (FAILED(hr))
                IDirectSoundCapture_Release((IDirectSoundCapture*)*ppv);
        }
    }
    else if (IsEqualIID(riid, &IID_ISpatialAudioClient))
    {
        hr = SpatialAudioClient_Create(iface, (ISpatialAudioClient**)ppv);
    }
    else
        ERR("Invalid/unknown iid %s\n", debugstr_guid(riid));

    if (FAILED(hr))
        *ppv = NULL;

    TRACE("Returning %08lx\n", hr);
    return hr;
}

static HRESULT WINAPI MMDevice_OpenPropertyStore(IMMDevice *iface, DWORD access, IPropertyStore **ppv)
{
    MMDevice *This = impl_from_IMMDevice(iface);
    TRACE("(%p)->(%lx,%p)\n", This, access, ppv);

    if (!ppv)
        return E_POINTER;
    return MMDevPropStore_Create(This, access, ppv);
}

static HRESULT WINAPI MMDevice_GetId(IMMDevice *iface, WCHAR **itemid)
{
    MMDevice *This = impl_from_IMMDevice(iface);
    WCHAR *str;
    GUID *id = &This->devguid;

    TRACE("(%p)->(%p)\n", This, itemid);
    if (!itemid)
        return E_POINTER;
    *itemid = str = CoTaskMemAlloc(56 * sizeof(WCHAR));
    if (!str)
        return E_OUTOFMEMORY;
    wsprintfW(str, L"{0.0.%u.00000000}.{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
              This->flow, id->Data1, id->Data2, id->Data3,
              id->Data4[0], id->Data4[1], id->Data4[2], id->Data4[3],
              id->Data4[4], id->Data4[5], id->Data4[6], id->Data4[7]);
    TRACE("returning %s\n", wine_dbgstr_w(str));
    return S_OK;
}

static HRESULT WINAPI MMDevice_GetState(IMMDevice *iface, DWORD *state)
{
    MMDevice *This = impl_from_IMMDevice(iface);
    TRACE("(%p)->(%p)\n", iface, state);

    if (!state)
        return E_POINTER;
    *state = ReadAcquire((LONG *)&This->state);
    return S_OK;
}

static const IMMDeviceVtbl MMDeviceVtbl =
{
    MMDevice_QueryInterface,
    MMDevice_AddRef,
    MMDevice_Release,
    MMDevice_Activate,
    MMDevice_OpenPropertyStore,
    MMDevice_GetId,
    MMDevice_GetState
};

static inline MMDevice *impl_from_IMMEndpoint(IMMEndpoint *iface)
{
    return CONTAINING_RECORD(iface, MMDevice, IMMEndpoint_iface);
}

static HRESULT WINAPI MMEndpoint_QueryInterface(IMMEndpoint *iface, REFIID riid, void **ppv)
{
    MMDevice *This = impl_from_IMMEndpoint(iface);
    TRACE("(%p)->(%s, %p)\n", This, debugstr_guid(riid), ppv);
    return IMMDevice_QueryInterface(&This->IMMDevice_iface, riid, ppv);
}

static ULONG WINAPI MMEndpoint_AddRef(IMMEndpoint *iface)
{
    MMDevice *This = impl_from_IMMEndpoint(iface);
    TRACE("(%p)\n", This);
    return IMMDevice_AddRef(&This->IMMDevice_iface);
}

static ULONG WINAPI MMEndpoint_Release(IMMEndpoint *iface)
{
    MMDevice *This = impl_from_IMMEndpoint(iface);
    TRACE("(%p)\n", This);
    return IMMDevice_Release(&This->IMMDevice_iface);
}

static HRESULT WINAPI MMEndpoint_GetDataFlow(IMMEndpoint *iface, EDataFlow *flow)
{
    MMDevice *This = impl_from_IMMEndpoint(iface);
    TRACE("(%p)->(%p)\n", This, flow);
    if (!flow)
        return E_POINTER;
    *flow = This->flow;
    return S_OK;
}

static const IMMEndpointVtbl MMEndpointVtbl =
{
    MMEndpoint_QueryInterface,
    MMEndpoint_AddRef,
    MMEndpoint_Release,
    MMEndpoint_GetDataFlow
};

static HRESULT MMDevCol_Create(IMMDeviceCollection **ppv, EDataFlow flow, DWORD state)
{
    MMDevColImpl *This;
    MMDevice *cur;
    UINT i = 0;

    This = malloc(sizeof(*This));
    *ppv = NULL;
    if (!This)
        return E_OUTOFMEMORY;
    This->IMMDeviceCollection_iface.lpVtbl = &MMDevColVtbl;
    This->ref = 1;
    This->devices = NULL;
    This->devices_count = 0;
    *ppv = &This->IMMDeviceCollection_iface;

    EnterCriticalSection(&device_lock);
    LIST_FOR_EACH_ENTRY(cur, &device_list, MMDevice, entry)
    {
        if ((cur->flow == flow || flow == eAll) && (cur->state & state))
            This->devices_count++;
    }

    if (This->devices_count)
    {
        This->devices = malloc(This->devices_count * sizeof(IMMDevice *));
        if (!This->devices)
        {
            LeaveCriticalSection(&device_lock);
            free(This);
            *ppv = NULL;
            return E_OUTOFMEMORY;
        }

        LIST_FOR_EACH_ENTRY(cur, &device_list, MMDevice, entry)
        {
            if ((cur->flow == flow || flow == eAll) && (cur->state & state))
            {
                This->devices[i] = &cur->IMMDevice_iface;
                IMMDevice_AddRef(This->devices[i]);
                i++;
            }
        }
    }

    LeaveCriticalSection(&device_lock);
    return S_OK;
}

static void MMDevCol_Destroy(MMDevColImpl *This)
{
    UINT i;
    for (i = 0; i < This->devices_count; i++)
        IMMDevice_Release(This->devices[i]);

    free(This->devices);
    free(This);
}

static HRESULT WINAPI MMDevCol_QueryInterface(IMMDeviceCollection *iface, REFIID riid, void **ppv)
{
    MMDevColImpl *This = impl_from_IMMDeviceCollection(iface);
    TRACE("(%p)->(%s, %p)\n", This, debugstr_guid(riid), ppv);

    if (!ppv)
        return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown)
        || IsEqualIID(riid, &IID_IMMDeviceCollection))
        *ppv = &This->IMMDeviceCollection_iface;
    else
        *ppv = NULL;
    if (!*ppv)
        return E_NOINTERFACE;
    IUnknown_AddRef((IUnknown*)*ppv);
    return S_OK;
}

static ULONG WINAPI MMDevCol_AddRef(IMMDeviceCollection *iface)
{
    MMDevColImpl *This = impl_from_IMMDeviceCollection(iface);
    LONG ref = InterlockedIncrement(&This->ref);
    TRACE("Refcount now %li\n", ref);
    return ref;
}

static ULONG WINAPI MMDevCol_Release(IMMDeviceCollection *iface)
{
    MMDevColImpl *This = impl_from_IMMDeviceCollection(iface);
    LONG ref = InterlockedDecrement(&This->ref);
    TRACE("Refcount now %li\n", ref);
    if (!ref)
        MMDevCol_Destroy(This);
    return ref;
}

static HRESULT WINAPI MMDevCol_GetCount(IMMDeviceCollection *iface, UINT *numdevs)
{
    MMDevColImpl *This = impl_from_IMMDeviceCollection(iface);

    TRACE("(%p)->(%p)\n", This, numdevs);
    if (!numdevs)
        return E_POINTER;

    *numdevs = This->devices_count;
    return S_OK;
}

static HRESULT WINAPI MMDevCol_Item(IMMDeviceCollection *iface, UINT n, IMMDevice **dev)
{
    MMDevColImpl *This = impl_from_IMMDeviceCollection(iface);

    TRACE("(%p)->(%u, %p)\n", This, n, dev);
    if (!dev)
        return E_POINTER;

    if (n >= This->devices_count)
    {
        WARN("Could not obtain item %u\n", n);
        *dev = NULL;
        return E_INVALIDARG;
    }

    *dev = This->devices[n];
    IMMDevice_AddRef(*dev);
    return S_OK;
}

static const IMMDeviceCollectionVtbl MMDevColVtbl =
{
    MMDevCol_QueryInterface,
    MMDevCol_AddRef,
    MMDevCol_Release,
    MMDevCol_GetCount,
    MMDevCol_Item
};

HRESULT MMDevEnum_Create(REFIID riid, void **ppv)
{
    HRESULT hr = IMMDeviceEnumerator_QueryInterface(&enumerator.IMMDeviceEnumerator_iface, riid, ppv);

    if (SUCCEEDED(hr)) MMDevEnum_StartEndpointNotifications();
    return hr;
}

void MMDevEnum_Free(void)
{
    MMDevice *device, *next;
    struct device *dev, *dev_next;

    LIST_FOR_EACH_ENTRY_SAFE(device, next, &device_list, MMDevice, entry)
        MMDevice_Destroy(device);
    RegCloseKey(key_render);
    RegCloseKey(key_capture);
    LIST_FOR_EACH_ENTRY_SAFE(dev, dev_next, &devices_cache, struct device, entry)
        free( dev );
}

static HRESULT WINAPI MMDevEnum_QueryInterface(IMMDeviceEnumerator *iface, REFIID riid, void **ppv)
{
    MMDevEnumImpl *This = impl_from_IMMDeviceEnumerator(iface);
    TRACE("(%p)->(%s, %p)\n", This, debugstr_guid(riid), ppv);

    if (!ppv)
        return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown)
        || IsEqualIID(riid, &IID_IMMDeviceEnumerator))
        *ppv = &This->IMMDeviceEnumerator_iface;
    else
        *ppv = NULL;
    if (!*ppv)
        return E_NOINTERFACE;
    IUnknown_AddRef((IUnknown*)*ppv);
    return S_OK;
}

static ULONG WINAPI MMDevEnum_AddRef(IMMDeviceEnumerator *iface)
{
    MMDevEnumImpl *This = impl_from_IMMDeviceEnumerator(iface);
    LONG ref = InterlockedIncrement(&This->ref);
    endpoint_notifications_addref();
    TRACE("Refcount now %li\n", ref);
    return ref;
}

static ULONG WINAPI MMDevEnum_Release(IMMDeviceEnumerator *iface)
{
    MMDevEnumImpl *This = impl_from_IMMDeviceEnumerator(iface);
    LONG ref = InterlockedDecrement(&This->ref);
    endpoint_notifications_release();
    TRACE("Refcount now %li\n", ref);
    return ref;
}

static HRESULT WINAPI MMDevEnum_EnumAudioEndpoints(IMMDeviceEnumerator *iface, EDataFlow flow, DWORD mask, IMMDeviceCollection **devices)
{
    MMDevEnumImpl *This = impl_from_IMMDeviceEnumerator(iface);
    TRACE("(%p)->(%u,%lu,%p)\n", This, flow, mask, devices);
    if (!devices)
        return E_POINTER;
    *devices = NULL;
    if (flow >= EDataFlow_enum_count)
        return E_INVALIDARG;
    if (mask & ~DEVICE_STATEMASK_ALL)
        return E_INVALIDARG;
    return MMDevCol_Create(devices, flow, mask);
}

static HRESULT WINAPI MMDevEnum_GetDefaultAudioEndpoint(IMMDeviceEnumerator *iface, EDataFlow flow, ERole role, IMMDevice **device)
{
    MMDevEnumImpl *This = impl_from_IMMDeviceEnumerator(iface);
    WCHAR reg_key[256];
    HKEY key;
    HRESULT hr;
    MMDevice *def;

    TRACE("(%p)->(%u,%u,%p)\n", This, flow, role, device);

    if (!device)
        return E_POINTER;

    if((flow != eRender && flow != eCapture) ||
            (role != eConsole && role != eMultimedia && role != eCommunications)){
        WARN("Unknown flow (%u) or role (%u)\n", flow, role);
        return E_INVALIDARG;
    }

    *device = NULL;

    if(!drvs.module_name[0])
        return E_NOTFOUND;

    lstrcpyW(reg_key, drv_keyW);
    lstrcatW(reg_key, L"\\");
    lstrcatW(reg_key, drvs.module_name);

    if(RegOpenKeyW(HKEY_CURRENT_USER, reg_key, &key) == ERROR_SUCCESS){
        const WCHAR *reg_x_name, *reg_vx_name;
        WCHAR def_id[256];
        DWORD size = sizeof(def_id), state;

        if(flow == eRender){
            reg_x_name = L"DefaultOutput";
            reg_vx_name = L"DefaultVoiceOutput";
        }else{
            reg_x_name = L"DefaultInput";
            reg_vx_name = L"DefaultVoiceInput";
        }

        if(role == eCommunications &&
                RegQueryValueExW(key, reg_vx_name, 0, NULL,
                    (BYTE*)def_id, &size) == ERROR_SUCCESS){
            hr = IMMDeviceEnumerator_GetDevice(iface, def_id, device);
            if(SUCCEEDED(hr)){
                if(SUCCEEDED(IMMDevice_GetState(*device, &state)) &&
                        state == DEVICE_STATE_ACTIVE){
                    RegCloseKey(key);
                    return S_OK;
                }
                IMMDevice_Release(*device);
                *device = NULL;
            }

            TRACE("Unable to find voice device %s\n", wine_dbgstr_w(def_id));
        }

        size = sizeof(def_id);
        if(RegQueryValueExW(key, reg_x_name, 0, NULL,
                    (BYTE*)def_id, &size) == ERROR_SUCCESS){
            hr = IMMDeviceEnumerator_GetDevice(iface, def_id, device);
            if(SUCCEEDED(hr)){
                if(SUCCEEDED(IMMDevice_GetState(*device, &state)) &&
                        state == DEVICE_STATE_ACTIVE){
                    RegCloseKey(key);
                    return S_OK;
                }
                IMMDevice_Release(*device);
                *device = NULL;
            }

            TRACE("Unable to find device %s\n", wine_dbgstr_w(def_id));
        }

        RegCloseKey(key);
    }

    EnterCriticalSection(&device_lock);
    def = flow == eRender ? MMDevice_def_play : MMDevice_def_rec;
    if (def) *device = &def->IMMDevice_iface;

    if (*device) IMMDevice_AddRef(*device);
    LeaveCriticalSection(&device_lock);
    return *device ? S_OK : E_NOTFOUND;
}

static HRESULT WINAPI MMDevEnum_GetDevice(IMMDeviceEnumerator *iface, const WCHAR *name, IMMDevice **device)
{
    MMDevEnumImpl *This = impl_from_IMMDeviceEnumerator(iface);
    MMDevice *impl;
    IMMDevice *dev = NULL;

    TRACE("(%p)->(%s,%p)\n", This, debugstr_w(name), device);

    if(!name || !device)
        return E_POINTER;

    EnterCriticalSection(&device_lock);
    LIST_FOR_EACH_ENTRY(impl, &device_list, MMDevice, entry)
    {
        HRESULT hr;
        WCHAR *str;
        dev = &impl->IMMDevice_iface;
        hr = IMMDevice_GetId(dev, &str);
        if (FAILED(hr))
        {
            WARN("GetId failed: %08lx\n", hr);
            continue;
        }

        if (str && !lstrcmpiW(str, name))
        {
            CoTaskMemFree(str);
            IMMDevice_AddRef(dev);
            *device = dev;
            LeaveCriticalSection(&device_lock);
            return S_OK;
        }
        CoTaskMemFree(str);
    }
    LeaveCriticalSection(&device_lock);
    TRACE("Could not find device %s\n", debugstr_w(name));
    return E_INVALIDARG;
}

struct NotificationClientWrapper {
    IMMNotificationClient *client;
    struct list entry;
    unsigned int refs;
    struct list calls;
};

struct notification_call
{
    struct list entry;
    DWORD thread_id;
};

static struct list g_notif_clients = LIST_INIT(g_notif_clients);
static struct notification_thread
{
    HANDLE stop_event;
    HMODULE module;
} *g_notif_thread;

static CRITICAL_SECTION g_notif_lock;
static CRITICAL_SECTION_DEBUG g_notif_lock_debug =
{
    0, 0, &g_notif_lock,
    { &g_notif_lock_debug.ProcessLocksList, &g_notif_lock_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": g_notif_lock") }
};
static CRITICAL_SECTION g_notif_lock = { &g_notif_lock_debug, -1, 0, 0, 0, 0 };
static CONDITION_VARIABLE g_notif_cv;

static struct NotificationClientWrapper **snapshot_notification_clients(unsigned int *count)
{
    struct NotificationClientWrapper *wrapper;
    struct NotificationClientWrapper **clients;
    unsigned int i = 0;

    EnterCriticalSection(&g_notif_lock);
    *count = list_count(&g_notif_clients);
    if (!(clients = malloc(max(1, *count) * sizeof(*clients))))
    {
        LeaveCriticalSection(&g_notif_lock);
        return NULL;
    }
    LIST_FOR_EACH_ENTRY(wrapper, &g_notif_clients,
            struct NotificationClientWrapper, entry)
    {
        clients[i++] = wrapper;
        ++wrapper->refs;
    }
    LeaveCriticalSection(&g_notif_lock);
    return clients;
}

static void release_notification_clients(struct NotificationClientWrapper **clients, unsigned int count)
{
    unsigned int i;

    EnterCriticalSection(&g_notif_lock);
    for (i = 0; i < count; ++i)
        if (!--clients[i]->refs) free(clients[i]);
    LeaveCriticalSection(&g_notif_lock);
    free(clients);
}

/* The application owns the client. Snapshots retain only our registration;
 * unregister prevents new calls and drains calls already using the client. */
static IMMNotificationClient *begin_notification(struct NotificationClientWrapper *wrapper,
                                                 struct notification_call *call)
{
    IMMNotificationClient *client;

    EnterCriticalSection(&g_notif_lock);
    if ((client = wrapper->client))
    {
        call->thread_id = GetCurrentThreadId();
        list_add_tail(&wrapper->calls, &call->entry);
    }
    LeaveCriticalSection(&g_notif_lock);
    return client;
}

static void end_notification(struct notification_call *call)
{
    EnterCriticalSection(&g_notif_lock);
    list_remove(&call->entry);
    WakeAllConditionVariable(&g_notif_cv);
    LeaveCriticalSection(&g_notif_lock);
}

static BOOL notification_in_progress(struct NotificationClientWrapper *wrapper)
{
    struct notification_call *call;

    LIST_FOR_EACH_ENTRY(call, &wrapper->calls, struct notification_call, entry)
        if (call->thread_id != GetCurrentThreadId()) return TRUE;
    return FALSE;
}

static void notify_default_clients(struct NotificationClientWrapper **clients, unsigned int count,
                                   EDataFlow flow, ERole role, const WCHAR *id)
{
    struct notification_call call;
    IMMNotificationClient *client;
    unsigned int i;

    for (i = 0; i < count; ++i)
    {
        if ((client = begin_notification(clients[i], &call)))
        {
            IMMNotificationClient_OnDefaultDeviceChanged(client, flow, role, id);
            end_notification(&call);
        }
        if (role == eConsole && (client = begin_notification(clients[i], &call)))
        {
            IMMNotificationClient_OnDefaultDeviceChanged(client, flow, eMultimedia, id);
            end_notification(&call);
        }
    }
}

static void notify_clients(EDataFlow flow, ERole role, const WCHAR *id)
{
    struct NotificationClientWrapper **clients;
    unsigned int count;

    if (!(clients = snapshot_notification_clients(&count))) return;
    notify_default_clients(clients, count, flow, role, id);
    release_notification_clients(clients, count);
}

enum endpoint_event_type { ENDPOINT_ADDED, ENDPOINT_REMOVED, ENDPOINT_STATE, ENDPOINT_PROPERTY };

struct endpoint_event
{
    enum endpoint_event_type type;
    MMDevice *device;
    DWORD state;
    PROPERTYKEY property;
};

struct endpoint_update
{
    GUID guid;
    EDataFlow flow;
    const WCHAR *name;
    BOOL is_default;
};

static IMMDevice *get_system_default(EDataFlow flow)
{
    MMDevice *device;

    EnterCriticalSection(&device_lock);
    device = flow == eRender ? MMDevice_def_play : MMDevice_def_rec;
    LeaveCriticalSection(&device_lock);
    return device ? &device->IMMDevice_iface : NULL;
}

static BOOL set_endpoint_state(MMDevice *device, DWORD state)
{
    WCHAR guid[39];
    HANDLE mutex;
    HKEY key;
    LONG ret;

    if (!(mutex = lock_endpoint_registration())) return FALSE;
    if (state != DEVICE_STATE_ACTIVE && device->pnp_present)
    {
        if (!MMDevice_Unregister(device, TRUE))
        {
            unlock_endpoint_registration(mutex);
            return FALSE;
        }
        device->pnp_present = FALSE;
    }
    StringFromGUID2(&device->devguid, guid, ARRAY_SIZE(guid));
    if (!(ret = RegOpenKeyExW(device->flow == eRender ? key_render : key_capture, guid, 0,
                            KEY_SET_VALUE | KEY_WOW64_64KEY, &key)))
    {
        ret = RegSetValueExW(key, L"DeviceState", 0, REG_DWORD, (BYTE *)&state, sizeof(state));
        RegCloseKey(key);
    }
    if (!ret)
    {
        EnterCriticalSection(&device_lock);
        WriteRelease((LONG *)&device->state, state);
        LeaveCriticalSection(&device_lock);
    }
    unlock_endpoint_registration(mutex);
    return !ret;
}

#define ENDPOINT_IDENTITY_PATH 1
#define ENDPOINT_IDENTITY_CONTAINER 2

static HRESULT get_endpoint_identity_changes(MMDevice *device, unsigned int *changes)
{
    PROPVARIANT path = {VT_EMPTY}, container = {VT_EMPTY};
    HRESULT hr;

    *changes = 0;
    if (FAILED(hr = get_driver_prop_value(&device->devguid, &devicepath_key, &path))) goto done;
    if (FAILED(hr = get_driver_prop_value(&device->devguid,
            (const PROPERTYKEY *)&DEVPKEY_Device_ContainerId, &container))) goto done;
    if (path.vt != device->device_path.vt || (path.vt == VT_LPWSTR &&
        wcscmp(path.pwszVal, device->device_path.pwszVal))) *changes |= ENDPOINT_IDENTITY_PATH;
    if (container.vt != device->container_id.vt || (container.vt == VT_CLSID &&
        !IsEqualGUID(container.puuid, device->container_id.puuid))) *changes |= ENDPOINT_IDENTITY_CONTAINER;
done:
    PropVariantClear(&path);
    PropVariantClear(&container);
    return hr;
}

/* The default endpoint keeps its GUID when the host changes sinks. Keep
 * explicit speaker choices separate from the driver's changing layout. */
static const WCHAR manual_speakers[] = L"WineManualSpeakers";

static BOOL update_speakers(MMDevice *device, const PROPVARIANT *before, const PROPVARIANT *after)
{
    const WAVEFORMATEXTENSIBLE *format;
    PROPVARIANT speakers = {VT_EMPTY};
    DWORD manual, size = sizeof(manual);
    WCHAR guid[39];
    BOOL changed = FALSE;
    LONG ret;

    if (device->flow != eRender || after->vt != VT_BLOB || after->blob.cbSize < sizeof(*format)) return FALSE;
    format = (const WAVEFORMATEXTENSIBLE *)after->blob.pBlobData;
    if (format->Format.wFormatTag != WAVE_FORMAT_EXTENSIBLE || !format->dwChannelMask) return FALSE;

    StringFromGUID2(&device->devguid, guid, ARRAY_SIZE(guid));
    ret = RegGetValueW(key_render, guid, manual_speakers, RRF_RT_REG_DWORD, NULL, &manual, &size);
    if (ret != ERROR_FILE_NOT_FOUND && (ret || manual)) return FALSE;
    if (FAILED(MMDevice_GetPropValue(&device->devguid, eRender, &PKEY_AudioEndpoint_PhysicalSpeakers, &speakers)))
        return FALSE;
    if (ret == ERROR_FILE_NOT_FOUND)
    {
        /* Older prefixes did not record whether winecfg changed the mask.
         * Preserve a layout that differs from the last published format. */
        const WAVEFORMATEXTENSIBLE *old = (const WAVEFORMATEXTENSIBLE *)before->blob.pBlobData;
        manual = speakers.vt == VT_UI4 && before->vt == VT_BLOB && before->blob.cbSize >= sizeof(*old) &&
                 old->Format.wFormatTag == WAVE_FORMAT_EXTENSIBLE && speakers.ulVal != old->dwChannelMask;
        if (RegSetKeyValueW(key_render, guid, manual_speakers, REG_DWORD, &manual, sizeof(manual)) || manual)
            goto done;
    }
    if (speakers.vt != VT_UI4 || speakers.ulVal != format->dwChannelMask)
    {
        PROPVARIANT value = {VT_UI4};
        value.ulVal = format->dwChannelMask;
        changed = SUCCEEDED(MMDevice_SetPropValue(&device->devguid, eRender, &PKEY_AudioEndpoint_PhysicalSpeakers, &value));
    }
done:
    PropVariantClear(&speakers);
    return changed;
}

static BOOL update_endpoint_format(MMDevice *device, BOOL *speakers_changed)
{
    PROPVARIANT before = {VT_EMPTY}, after = {VT_EMPTY};
    BOOL changed = FALSE;

    MMDevice_GetPropValue(&device->devguid, device->flow, &PKEY_AudioEngine_DeviceFormat, &before);
    if (SUCCEEDED(set_format(device)) &&
        SUCCEEDED(MMDevice_GetPropValue(&device->devguid, device->flow, &PKEY_AudioEngine_DeviceFormat, &after)))
    {
        *speakers_changed = update_speakers(device, &before, &after);
        changed = before.vt != after.vt || (after.vt == VT_BLOB &&
                  (before.blob.cbSize != after.blob.cbSize ||
                   memcmp(before.blob.pBlobData, after.blob.pBlobData, after.blob.cbSize)));
    }
    PropVariantClear(&before);
    PropVariantClear(&after);
    return changed;
}

static void dispatch_endpoint_events(struct NotificationClientWrapper **clients, unsigned int client_count,
                                     struct endpoint_event *events, unsigned int count)
{
    struct notification_call call;
    IMMNotificationClient *client;
    unsigned int i, j;
    WCHAR *id;

    for (i = 0; i < count; ++i)
    {
        if (FAILED(MMDevice_GetId(&events[i].device->IMMDevice_iface, &id))) continue;
        for (j = 0; j < client_count; ++j)
        {
            if (!(client = begin_notification(clients[j], &call))) continue;
            switch (events[i].type)
            {
            case ENDPOINT_ADDED:
                IMMNotificationClient_OnDeviceAdded(client, id);
                break;
            case ENDPOINT_REMOVED:
                IMMNotificationClient_OnDeviceRemoved(client, id);
                break;
            case ENDPOINT_STATE:
                IMMNotificationClient_OnDeviceStateChanged(client, id, events[i].state);
                break;
            case ENDPOINT_PROPERTY:
                IMMNotificationClient_OnPropertyValueChanged(client, id, events[i].property);
                break;
            }
            end_notification(&call);
        }
        CoTaskMemFree(id);
    }
}

static HRESULT refresh_endpoint_devices(unsigned int changes)
{
    static unsigned int generation;
    struct get_endpoint_ids_params snapshots[2] = {{0}};
    struct endpoint_update *updates = NULL;
    struct endpoint_event *events = NULL;
    struct NotificationClientWrapper **clients = NULL;
    IMMDevice *defaults[2][2] = {{0}}, *current;
    MMDevice *new_defaults[2] = {0};
    unsigned int client_count, count = 0, event_count = 0, old_count, i, j, role;
    MMDevice *device;
    EDataFlow flow;
    HANDLE registration_mutex = NULL;
    struct endpoint_changes_params refresh = {.refresh = TRUE};
    NTSTATUS status;
    HRESULT hr;

    /* Serialize observation with publication, not just the registry writes.
     * A process delayed after a removal must see a later arrival before it
     * can retire another process's freshly restored PnP registration. */
    if (!(registration_mutex = lock_endpoint_registration())) return E_FAIL;
    status = __wine_unix_call(drvs.module_unixlib, wait_endpoint_changes, &refresh);
    if (status == STATUS_DEVICE_NOT_CONNECTED || status == STATUS_RETRY || status == STATUS_CANCELLED)
    {
        BOOL disconnected = refresh.disconnected;

        __wine_unix_call(drvs.module_unixlib, stop_endpoint_notifications, NULL);
        status = __wine_unix_call(drvs.module_unixlib, start_endpoint_notifications, NULL);
        if (!status) status = __wine_unix_call(drvs.module_unixlib, wait_endpoint_changes, &refresh);
        /* The previous wait published the empty graph after a proven core
         * disconnect. A fresh connection attempt under the lock confirms
         * that another process hasn't already observed a restarted server. */
        else if (status == STATUS_DEVICE_NOT_CONNECTED && disconnected) status = STATUS_SUCCESS;
    }
    if (status) { hr = HRESULT_FROM_NT(status); goto done; }
    changes |= refresh.changes;

    /* Both driver lists come from one published snapshot. A failed query must
     * not turn missing results into device removals. */
    for (flow = eRender; flow <= eCapture; ++flow)
    {
        if (FAILED(hr = get_driver_endpoints(flow, &snapshots[flow]))) goto done;
        if (snapshots[flow].num > snapshots[flow].size / sizeof(struct endpoint))
        {
            hr = E_UNEXPECTED;
            goto done;
        }
    }
    count = snapshots[eRender].num + snapshots[eCapture].num;
    if (!(updates = calloc(max(1, count), sizeof(*updates)))) { hr = E_OUTOFMEMORY; goto done; }
    for (flow = eRender, j = 0; flow <= eCapture; ++flow)
        for (i = 0; i < snapshots[flow].num; ++i, ++j)
        {
            struct get_endpoint_ids_params *p = &snapshots[flow];
            const char *name = (char *)p->endpoints + p->endpoints[i].device;

            if (!get_device_guid(flow, name, &updates[j].guid)) { hr = E_FAIL; goto done; }
            updates[j].flow = flow;
            updates[j].name = (WCHAR *)((char *)p->endpoints + p->endpoints[i].name);
            updates[j].is_default = p->default_idx == i;
        }
    EnterCriticalSection(&device_lock);
    old_count = list_count(&device_list);
    if (!++generation)
    {
        ++generation;
        LIST_FOR_EACH_ENTRY(device, &device_list, MMDevice, entry) device->generation = 0;
    }
    LeaveCriticalSection(&device_lock);
    if ((size_t)old_count > (SIZE_MAX / sizeof(*events) - 1) / 2 ||
        (size_t)count > (SIZE_MAX / sizeof(*events) - (size_t)old_count * 2 - 1) / 8)
    {
        hr = E_OUTOFMEMORY;
        goto done;
    }
    if (!(events = calloc((size_t)old_count * 2 + (size_t)count * 8 + 1, sizeof(*events))) ||
        !(clients = snapshot_notification_clients(&client_count))) { hr = E_OUTOFMEMORY; goto done; }
    for (flow = eRender; flow <= eCapture; ++flow)
        for (role = 0; role < 2; ++role)
            MMDevEnum_GetDefaultAudioEndpoint(&enumerator.IMMDeviceEnumerator_iface, flow,
                                             role ? eCommunications : eConsole, &defaults[flow][role]);

    for (i = 0; i < count; ++i)
    {
        struct endpoint_update *update = &updates[i];
        unsigned int identity_changes = 0;
        BOOL added, renamed, speakers_changed = FALSE;

        EnterCriticalSection(&device_lock);
        LIST_FOR_EACH_ENTRY(device, &device_list, MMDevice, entry)
            if (device->flow == update->flow && IsEqualGUID(&device->devguid, &update->guid)) break;
        if (&device->entry == &device_list) device = NULL;
        added = !device || device->state != DEVICE_STATE_ACTIVE;
        renamed = device && wcscmp(device->drv_id, update->name);
        LeaveCriticalSection(&device_lock);
        if (device && FAILED(hr = get_endpoint_identity_changes(device, &identity_changes))) goto notify;
        if (added || renamed || identity_changes || !device->pnp_present || !MMDevice_IsRegistered(device))
            device = MMDevice_Create(update->name, &update->guid, update->flow, DEVICE_STATE_ACTIVE,
                                     update->is_default, TRUE);
        if (!device) { hr = E_OUTOFMEMORY; goto notify; }
        if (update->is_default) new_defaults[update->flow] = device;
        device->generation = generation;
        if (added)
        {
            events[event_count++] = (struct endpoint_event){ENDPOINT_ADDED, device};
            events[event_count++] = (struct endpoint_event){ENDPOINT_STATE, device, DEVICE_STATE_ACTIVE};
        }
        if (renamed || (!added && (identity_changes & ENDPOINT_IDENTITY_PATH)))
        {
            events[event_count++] = (struct endpoint_event){ENDPOINT_PROPERTY, device, 0,
                *(const PROPERTYKEY *)&DEVPKEY_Device_FriendlyName};
            events[event_count++] = (struct endpoint_event){ENDPOINT_PROPERTY, device, 0,
                *(const PROPERTYKEY *)&DEVPKEY_DeviceInterface_FriendlyName};
        }
        if (!added && (identity_changes & ENDPOINT_IDENTITY_PATH))
            events[event_count++] = (struct endpoint_event){ENDPOINT_PROPERTY, device, 0, devicepath_key};
        if (!added && (identity_changes & ENDPOINT_IDENTITY_CONTAINER))
            events[event_count++] = (struct endpoint_event){ENDPOINT_PROPERTY, device, 0,
                *(const PROPERTYKEY *)&DEVPKEY_Device_ContainerId};
        if (update_endpoint_format(device, &speakers_changed) && !added)
        {
            events[event_count++] = (struct endpoint_event){ENDPOINT_PROPERTY, device, 0,
                PKEY_AudioEngine_DeviceFormat};
            events[event_count++] = (struct endpoint_event){ENDPOINT_PROPERTY, device, 0,
                PKEY_AudioEngine_OEMFormat};
        }
        if (speakers_changed && !added)
            events[event_count++] = (struct endpoint_event){ENDPOINT_PROPERTY, device, 0,
                PKEY_AudioEndpoint_PhysicalSpeakers};
    }
    EnterCriticalSection(&device_lock);
    MMDevice_def_play = new_defaults[eRender];
    MMDevice_def_rec = new_defaults[eCapture];
    LeaveCriticalSection(&device_lock);
    /* Only this worker mutates the list after initialization. Objects remain
     * alive for existing IMMDevice references and immutable collections. */
    LIST_FOR_EACH_ENTRY(device, &device_list, MMDevice, entry)
        if (device->generation != generation &&
            (device->state == DEVICE_STATE_ACTIVE || device->pnp_present))
        {
            BOOL removed = device->state == DEVICE_STATE_ACTIVE;

            if (!set_endpoint_state(device, DEVICE_STATE_NOTPRESENT)) { hr = E_FAIL; goto notify; }
            if (removed)
            {
                events[event_count++] = (struct endpoint_event){ENDPOINT_STATE, device, DEVICE_STATE_NOTPRESENT};
                events[event_count++] = (struct endpoint_event){ENDPOINT_REMOVED, device};
            }
        }
    hr = S_OK;

notify:
    unlock_endpoint_registration(registration_mutex);
    registration_mutex = NULL;
    /* Never enter application code with a driver, device or callback-list lock. */
    dispatch_endpoint_events(clients, client_count, events, event_count);
    for (flow = eRender; flow <= eCapture; ++flow)
        for (role = 0; role < 2; ++role)
        {
            WCHAR *id = NULL;
            unsigned int mask = flow == eRender ? ENDPOINT_CHANGE_DEFAULT_RENDER : ENDPOINT_CHANGE_DEFAULT_CAPTURE;

            current = NULL;
            MMDevEnum_GetDefaultAudioEndpoint(&enumerator.IMMDeviceEnumerator_iface, flow,
                                             role ? eCommunications : eConsole, &current);
            if (current != defaults[flow][role] || ((changes & mask) && current == get_system_default(flow)))
            {
                if (current) IMMDevice_GetId(current, &id);
                notify_default_clients(clients, client_count, flow, role ? eCommunications : eConsole, id);
                CoTaskMemFree(id);
            }
            if (current) IMMDevice_Release(current);
        }

done:
    if (registration_mutex) unlock_endpoint_registration(registration_mutex);
    for (flow = eRender; flow <= eCapture; ++flow)
    {
        free(snapshots[flow].endpoints);
        for (role = 0; role < 2; ++role)
            if (defaults[flow][role]) IMMDevice_Release(defaults[flow][role]);
    }
    if (clients) release_notification_clients(clients, client_count);
    free(updates);
    free(events);
    return hr;
}

struct endpoint_worker
{
    HMODULE module;
    HANDLE idle, ready;
    DWORD thread_id;
};

static CRITICAL_SECTION endpoint_worker_lock;
static CRITICAL_SECTION_DEBUG endpoint_worker_lock_debug =
{
    0, 0, &endpoint_worker_lock,
    { &endpoint_worker_lock_debug.ProcessLocksList, &endpoint_worker_lock_debug.ProcessLocksList },
    0, 0, { (DWORD_PTR)(__FILE__ ": endpoint_worker_lock") }
};
static CRITICAL_SECTION endpoint_worker_lock = { &endpoint_worker_lock_debug, -1, 0, 0, 0, 0 };
static struct endpoint_worker *endpoint_worker;
static unsigned int endpoint_users;

static void endpoint_notifications_addref(void)
{
    if (!drvs.endpoint_notifications) return;
    EnterCriticalSection(&endpoint_worker_lock);
    ++endpoint_users;
    if (endpoint_worker) ResetEvent(endpoint_worker->idle);
    LeaveCriticalSection(&endpoint_worker_lock);
}

static void endpoint_notifications_release(void)
{
    if (!drvs.endpoint_notifications) return;
    EnterCriticalSection(&endpoint_worker_lock);
    assert(endpoint_users);
    if (!--endpoint_users && endpoint_worker)
    {
        SetEvent(endpoint_worker->idle);
        __wine_unix_call(drvs.module_unixlib, interrupt_endpoint_notifications, NULL);
    }
    LeaveCriticalSection(&endpoint_worker_lock);
}

/* Check only outside reconciliation: its temporary IMMDevice references must
 * have been released first. No path under this lock acquires device_lock. */
static BOOL endpoint_worker_idle(struct endpoint_worker *worker)
{
    BOOL idle;

    EnterCriticalSection(&endpoint_worker_lock);
    if ((idle = !endpoint_users))
    {
        __wine_unix_call(drvs.module_unixlib, stop_endpoint_notifications, NULL);
        endpoint_worker = NULL;
    }
    LeaveCriticalSection(&endpoint_worker_lock);
    return idle;
}

static DWORD WINAPI endpoint_notification_thread(void *arg)
{
    struct endpoint_worker *worker = arg;
    struct endpoint_changes_params params = {0};
    HMODULE module = worker->module;
    NTSTATUS status;
    unsigned int delay = 1000;
    BOOL connected = FALSE, initialized;
    HRESULT hr;

    SetThreadDescription(GetCurrentThread(), L"wine_mmdevapi_hotplug");
    initialized = SUCCEEDED(hr = CoInitializeEx(NULL, COINIT_MULTITHREADED));
    if (initialized)
    {
        for (;;)
        {
            if (endpoint_worker_idle(worker)) break;
            if (!connected)
            {
                status = __wine_unix_call(drvs.module_unixlib, start_endpoint_notifications, NULL);
                if (status)
                {
                    /* Do not hold up enumerator creation while the host is
                     * unavailable. Keep retrying while there are consumers. */
                    SetEvent(worker->ready);
                    WaitForSingleObject(worker->idle, delay);
                    delay = min(delay * 2, 30000);
                }
                else
                {
                    connected = TRUE;
                    delay = 1000;
                }
                continue;
            }
            status = __wine_unix_call(drvs.module_unixlib, wait_endpoint_changes, &params);
            if (status == STATUS_ALERTED) continue;
            if (status == STATUS_NO_MEMORY)
            {
                SetEvent(worker->ready);
                WaitForSingleObject(worker->idle, 100);
                continue;
            }
            if (status)
            {
                SetEvent(worker->ready);
                __wine_unix_call(drvs.module_unixlib, stop_endpoint_notifications, NULL);
                connected = FALSE;
                WaitForSingleObject(worker->idle, 1000);
                continue;
            }
            delay = 100;
            while (FAILED(refresh_endpoint_devices(params.changes)))
            {
                SetEvent(worker->ready);
                if (WaitForSingleObject(worker->idle, delay) == WAIT_OBJECT_0) break;
                delay = min(delay * 2, 1000);
            }
            SetEvent(worker->ready);
        }
        CoUninitialize();
    }
    else
    {
        WARN("Unable to initialize hotplug COM apartment, hr %#lx.\n", hr);
        EnterCriticalSection(&endpoint_worker_lock);
        endpoint_worker = NULL;
        LeaveCriticalSection(&endpoint_worker_lock);
    }
    SetEvent(worker->ready);
    CloseHandle(worker->ready);
    CloseHandle(worker->idle);
    free(worker);
    FreeLibraryAndExitThread(module, 0);
}

void MMDevEnum_StartEndpointNotifications(void)
{
    struct endpoint_worker *worker;
    HANDLE thread, ready = NULL;
    HMODULE module;

    if (!drvs.endpoint_notifications) return;
    /* The loader lock must precede private locks: DLL detach callbacks can
     * release an enumerator or unregister a notification client. */
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                            (const WCHAR *)endpoint_notification_thread, &module)) return;
    EnterCriticalSection(&endpoint_worker_lock);
    if (!(worker = endpoint_worker))
    {
        if (!(worker = calloc(1, sizeof(*worker)))) goto done;
        worker->module = module;
        if (!(worker->idle = CreateEventW(NULL, TRUE, FALSE, NULL)) ||
            !(worker->ready = CreateEventW(NULL, TRUE, FALSE, NULL)))
            goto failed;
        endpoint_worker = worker;
        if (!(thread = CreateThread(NULL, 0, endpoint_notification_thread, worker, 0, &worker->thread_id)))
        {
            endpoint_worker = NULL;
            goto failed;
        }
        CloseHandle(thread);
        module = NULL; /* The worker owns the module reference. */
    }
    if (GetCurrentThreadId() != worker->thread_id)
        DuplicateHandle(GetCurrentProcess(), worker->ready, GetCurrentProcess(),
                        &ready, SYNCHRONIZE, FALSE, 0);
done:
    LeaveCriticalSection(&endpoint_worker_lock);
    if (module) FreeLibrary(module);
    /* Only enumerator creation waits for the first snapshot, never AddRef
     * under device_lock, nor a callback re-entering on the worker itself. */
    if (ready)
    {
        WaitForSingleObject(ready, INFINITE);
        CloseHandle(ready);
    }
    return;

failed:
    if (worker->ready) CloseHandle(worker->ready);
    if (worker->idle) CloseHandle(worker->idle);
    free(worker);
    goto done;
}


static BOOL notify_if_changed(EDataFlow flow, ERole role, HKEY key,
                              const WCHAR *val_name, WCHAR *old_val, IMMDevice *def_dev)
{
    WCHAR new_val[64], *id;
    DWORD size;
    HRESULT hr;

    size = sizeof(new_val);
    if(RegQueryValueExW(key, val_name, 0, NULL,
                (BYTE*)new_val, &size) != ERROR_SUCCESS){
        if(old_val[0] != 0){
            /* set by user -> system default */
            if(def_dev){
                hr = IMMDevice_GetId(def_dev, &id);
                if(FAILED(hr)){
                    ERR("GetId failed: %08lx\n", hr);
                    return FALSE;
                }
            }else
                id = NULL;

            notify_clients(flow, role, id);
            old_val[0] = 0;
            CoTaskMemFree(id);

            return TRUE;
        }

        /* system default -> system default, noop */
        return FALSE;
    }

    if(!lstrcmpW(old_val, new_val)){
        /* set by user -> same value */
        return FALSE;
    }

    if(new_val[0] != 0){
        /* set by user -> different value */
        notify_clients(flow, role, new_val);
        memcpy(old_val, new_val, sizeof(new_val));
        return TRUE;
    }

    /* set by user -> system default */
    if(def_dev){
        hr = IMMDevice_GetId(def_dev, &id);
        if(FAILED(hr)){
            ERR("GetId failed: %08lx\n", hr);
            return FALSE;
        }
    }else
        id = NULL;

    notify_clients(flow, role, id);
    old_val[0] = 0;
    CoTaskMemFree(id);

    return TRUE;
}

static DWORD WINAPI notif_thread_proc(void *user)
{
    struct notification_thread *thread = user;
    HANDLE events[2] = {thread->stop_event, NULL};
    HKEY key = NULL;
    WCHAR reg_key[256];
    WCHAR out_name[64], vout_name[64], in_name[64], vin_name[64];
    DWORD size, status;
    HMODULE module = thread->module;

    SetThreadDescription(GetCurrentThread(), L"wine_mmdevapi_notification");

    lstrcpyW(reg_key, drv_keyW);
    lstrcatW(reg_key, L"\\");
    lstrcatW(reg_key, drvs.module_name);

    if ((status = RegCreateKeyExW(HKEY_CURRENT_USER, reg_key, 0, NULL, 0,
                                  MAXIMUM_ALLOWED, NULL, &key, NULL)))
    {
        ERR("RegCreateKeyEx failed: %lu\n", status);
        goto done;
    }
    if (!(events[1] = CreateEventW(NULL, FALSE, FALSE, NULL))) goto done;
    if ((status = RegNotifyChangeKeyValue(key, FALSE, REG_NOTIFY_CHANGE_LAST_SET, events[1], TRUE)))
    {
        ERR("RegNotifyChangeKeyValue failed: %lu\n", status);
        goto done;
    }

    size = sizeof(out_name);
    if(RegQueryValueExW(key, L"DefaultOutput", 0, NULL, (BYTE*)out_name, &size) != ERROR_SUCCESS)
        out_name[0] = 0;

    size = sizeof(vout_name);
    if(RegQueryValueExW(key, L"DefaultVoiceOutput", 0, NULL, (BYTE*)vout_name, &size) != ERROR_SUCCESS)
        vout_name[0] = 0;

    size = sizeof(in_name);
    if(RegQueryValueExW(key, L"DefaultInput", 0, NULL, (BYTE*)in_name, &size) != ERROR_SUCCESS)
        in_name[0] = 0;

    size = sizeof(vin_name);
    if(RegQueryValueExW(key, L"DefaultVoiceInput", 0, NULL, (BYTE*)vin_name, &size) != ERROR_SUCCESS)
        vin_name[0] = 0;

    for (;;)
    {
        status = WaitForMultipleObjects(ARRAY_SIZE(events), events, FALSE, INFINITE);
        if (status == WAIT_OBJECT_0)
        {
            EnterCriticalSection(&g_notif_lock);
            if (list_empty(&g_notif_clients))
            {
                g_notif_thread = NULL;
                LeaveCriticalSection(&g_notif_lock);
                break;
            }
            /* A new registration arrived before this worker retired. */
            ResetEvent(thread->stop_event);
            LeaveCriticalSection(&g_notif_lock);
            continue;
        }
        if (status != WAIT_OBJECT_0 + 1) goto done;
        /* Keep watching while callbacks run, including reentrant changes. */
        if ((status = RegNotifyChangeKeyValue(key, FALSE, REG_NOTIFY_CHANGE_LAST_SET, events[1], TRUE)))
        {
            ERR("RegNotifyChangeKeyValue failed: %lu\n", status);
            goto done;
        }

        notify_if_changed(eRender, eConsole, key, L"DefaultOutput",
                out_name, get_system_default(eRender));
        notify_if_changed(eRender, eCommunications, key, L"DefaultVoiceOutput",
                vout_name, get_system_default(eRender));
        notify_if_changed(eCapture, eConsole, key, L"DefaultInput",
                in_name, get_system_default(eCapture));
        notify_if_changed(eCapture, eCommunications, key, L"DefaultVoiceInput",
                vin_name, get_system_default(eCapture));

    }

done:
    EnterCriticalSection(&g_notif_lock);
    if (g_notif_thread == thread) g_notif_thread = NULL;
    LeaveCriticalSection(&g_notif_lock);
    if (key) RegCloseKey(key);
    if (events[1]) CloseHandle(events[1]);
    CloseHandle(thread->stop_event);
    free(thread);
    FreeLibraryAndExitThread(module, 0);
}

static HRESULT WINAPI MMDevEnum_RegisterEndpointNotificationCallback(IMMDeviceEnumerator *iface, IMMNotificationClient *client)
{
    MMDevEnumImpl *This = impl_from_IMMDeviceEnumerator(iface);
    struct NotificationClientWrapper *wrapper;
    struct notification_thread *thread = NULL;
    HANDLE handle;
    HMODULE module;
    HRESULT hr = S_OK;

    TRACE("(%p)->(%p)\n", This, client);

    if(!client)
        return E_POINTER;

    wrapper = malloc(sizeof(*wrapper));
    if(!wrapper)
        return E_OUTOFMEMORY;

    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                           (const WCHAR *)notif_thread_proc, &module))
    {
        hr = HRESULT_FROM_WIN32(GetLastError());
        free(wrapper);
        return hr;
    }
    wrapper->client = client;
    wrapper->refs = 1;
    list_init(&wrapper->calls);

    endpoint_notifications_addref();
    EnterCriticalSection(&g_notif_lock);

    list_add_tail(&g_notif_clients, &wrapper->entry);

    if (!g_notif_thread)
    {
        if (!(thread = calloc(1, sizeof(*thread)))) hr = E_OUTOFMEMORY;
        else if (!(thread->stop_event = CreateEventW(NULL, TRUE, FALSE, NULL)))
            hr = HRESULT_FROM_WIN32(GetLastError());
        else
        {
            thread->module = module;
            g_notif_thread = thread;
            if ((handle = CreateThread(NULL, 0, notif_thread_proc, thread, 0, NULL)))
            {
                CloseHandle(handle);
                module = NULL; /* The worker owns the module reference. */
            }
            else
            {
                hr = HRESULT_FROM_WIN32(GetLastError());
                g_notif_thread = NULL;
            }
        }
        if (FAILED(hr)) list_remove(&wrapper->entry);
    }
    else ResetEvent(g_notif_thread->stop_event);

    LeaveCriticalSection(&g_notif_lock);

    if (FAILED(hr))
    {
        if (thread)
        {
            if (thread->stop_event) CloseHandle(thread->stop_event);
            free(thread);
        }
        free(wrapper);
        endpoint_notifications_release();
    }
    if (module) FreeLibrary(module);
    return hr;
}

static HRESULT WINAPI MMDevEnum_UnregisterEndpointNotificationCallback(IMMDeviceEnumerator *iface, IMMNotificationClient *client)
{
    MMDevEnumImpl *This = impl_from_IMMDeviceEnumerator(iface);
    struct NotificationClientWrapper *wrapper;

    TRACE("(%p)->(%p)\n", This, client);

    if(!client)
        return E_POINTER;

    /* Other threads have already been terminated. Their in-flight calls
     * cannot finish, and their stack records must no longer be inspected. */
    if (RtlDllShutdownInProgress()) return S_OK;

    EnterCriticalSection(&g_notif_lock);

    LIST_FOR_EACH_ENTRY(wrapper, &g_notif_clients, struct NotificationClientWrapper, entry){
        if(wrapper->client == client){
            list_remove(&wrapper->entry);
            wrapper->client = NULL;
            if (list_empty(&g_notif_clients) && g_notif_thread) SetEvent(g_notif_thread->stop_event);
            /* Release the list lock while waiting. A callback must be able
             * to finish, and unrelated registrations must remain usable.
             * Do not wait on our own stack if a callback unregisters itself. */
            while (notification_in_progress(wrapper))
                SleepConditionVariableCS(&g_notif_cv, &g_notif_lock, INFINITE);
            if (!--wrapper->refs) free(wrapper);
            LeaveCriticalSection(&g_notif_lock);
            endpoint_notifications_release();
            return S_OK;
        }
    }

    LeaveCriticalSection(&g_notif_lock);

    return E_NOTFOUND;
}

static const IMMDeviceEnumeratorVtbl MMDevEnumVtbl =
{
    MMDevEnum_QueryInterface,
    MMDevEnum_AddRef,
    MMDevEnum_Release,
    MMDevEnum_EnumAudioEndpoints,
    MMDevEnum_GetDefaultAudioEndpoint,
    MMDevEnum_GetDevice,
    MMDevEnum_RegisterEndpointNotificationCallback,
    MMDevEnum_UnregisterEndpointNotificationCallback
};

static MMDevEnumImpl enumerator =
{
    {&MMDevEnumVtbl},
    1,
};

static HRESULT MMDevPropStore_Create(MMDevice *parent, DWORD access, IPropertyStore **ppv)
{
    MMDevPropStore *This;
    if (access != STGM_READ
        && access != STGM_WRITE
        && access != STGM_READWRITE)
    {
        WARN("Invalid access %08lx\n", access);
        return E_INVALIDARG;
    }
    This = malloc(sizeof(*This));
    *ppv = &This->IPropertyStore_iface;
    if (!This)
        return E_OUTOFMEMORY;
    This->IPropertyStore_iface.lpVtbl = &MMDevPropVtbl;
    This->ref = 1;
    This->parent = parent;
    IMMDevice_AddRef(&parent->IMMDevice_iface);
    This->access = access;
    return S_OK;
}

static void MMDevPropStore_Destroy(MMDevPropStore *This)
{
    IMMDevice_Release(&This->parent->IMMDevice_iface);
    free(This);
}

static HRESULT WINAPI MMDevPropStore_QueryInterface(IPropertyStore *iface, REFIID riid, void **ppv)
{
    MMDevPropStore *This = impl_from_IPropertyStore(iface);
    TRACE("(%p)->(%s, %p)\n", This, debugstr_guid(riid), ppv);

    if (!ppv)
        return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown)
        || IsEqualIID(riid, &IID_IPropertyStore))
        *ppv = &This->IPropertyStore_iface;
    else
        *ppv = NULL;
    if (!*ppv)
        return E_NOINTERFACE;
    IUnknown_AddRef((IUnknown*)*ppv);
    return S_OK;
}

static ULONG WINAPI MMDevPropStore_AddRef(IPropertyStore *iface)
{
    MMDevPropStore *This = impl_from_IPropertyStore(iface);
    LONG ref = InterlockedIncrement(&This->ref);
    TRACE("Refcount now %li\n", ref);
    return ref;
}

static ULONG WINAPI MMDevPropStore_Release(IPropertyStore *iface)
{
    MMDevPropStore *This = impl_from_IPropertyStore(iface);
    LONG ref = InterlockedDecrement(&This->ref);
    TRACE("Refcount now %li\n", ref);
    if (!ref)
        MMDevPropStore_Destroy(This);
    return ref;
}

static HRESULT WINAPI MMDevPropStore_GetCount(IPropertyStore *iface, DWORD *nprops)
{
    MMDevPropStore *This = impl_from_IPropertyStore(iface);
    WCHAR buffer[50];
    DWORD i = 0;
    HKEY propkey;
    HRESULT hr;

    TRACE("(%p)->(%p)\n", iface, nprops);
    if (!nprops)
        return E_POINTER;
    hr = MMDevPropStore_OpenPropKey(&This->parent->devguid, This->parent->flow, &propkey);
    if (FAILED(hr))
        return hr;
    *nprops = 0;
    do {
        DWORD len = ARRAY_SIZE(buffer);
        if (RegEnumValueW(propkey, i, buffer, &len, NULL, NULL, NULL, NULL) != ERROR_SUCCESS)
            break;
        i++;
    } while (1);
    RegCloseKey(propkey);
    TRACE("Returning %li\n", i);
    *nprops = i;
    return S_OK;
}

static HRESULT WINAPI MMDevPropStore_GetAt(IPropertyStore *iface, DWORD prop, PROPERTYKEY *key)
{
    MMDevPropStore *This = impl_from_IPropertyStore(iface);
    WCHAR buffer[50];
    DWORD len = ARRAY_SIZE(buffer);
    HRESULT hr;
    HKEY propkey;

    TRACE("(%p)->(%lu,%p)\n", iface, prop, key);
    if (!key)
        return E_POINTER;

    hr = MMDevPropStore_OpenPropKey(&This->parent->devguid, This->parent->flow, &propkey);
    if (FAILED(hr))
        return hr;

    if (RegEnumValueW(propkey, prop, buffer, &len, NULL, NULL, NULL, NULL) != ERROR_SUCCESS
        || len <= 39)
    {
        WARN("GetAt %lu failed\n", prop);
        return E_INVALIDARG;
    }
    RegCloseKey(propkey);
    buffer[38] = 0;
    CLSIDFromString(buffer, &key->fmtid);
    key->pid = wcstol(&buffer[39], NULL, 10);
    return S_OK;
}

static HRESULT WINAPI MMDevPropStore_GetValue(IPropertyStore *iface, REFPROPERTYKEY key, PROPVARIANT *pv)
{
    MMDevPropStore *This = impl_from_IPropertyStore(iface);
    HRESULT hres;
    TRACE("(%p)->(\"%s,%lu\", %p)\n", This, key ? debugstr_guid(&key->fmtid) : NULL, key ? key->pid : 0, pv);

    if (!key || !pv)
        return E_POINTER;
    if (This->access != STGM_READ
        && This->access != STGM_READWRITE)
        return STG_E_ACCESSDENIED;

    /* Special case */
    if (IsEqualPropertyKey(*key, PKEY_AudioEndpoint_GUID))
    {
        pv->vt = VT_LPWSTR;
        pv->pwszVal = CoTaskMemAlloc(39 * sizeof(WCHAR));
        if (!pv->pwszVal)
            return E_OUTOFMEMORY;
        StringFromGUID2(&This->parent->devguid, pv->pwszVal, 39);
        return S_OK;
    }

    hres = MMDevice_GetPropValue(&This->parent->devguid, This->parent->flow, key, pv);
    if (FAILED(hres))
        return hres;

    if (WARN_ON(mmdevapi))
    {
        if ((IsEqualPropertyKey(*key, DEVPKEY_Device_FriendlyName) ||
             IsEqualPropertyKey(*key, DEVPKEY_DeviceInterface_FriendlyName) ||
             IsEqualPropertyKey(*key, DEVPKEY_Device_DeviceDesc)) &&
            pv->vt == VT_LPWSTR && wcslen(pv->pwszVal) > 62)
            WARN("Returned name exceeds length limit of some broken apps/libs, might crash: %s\n", debugstr_w(pv->pwszVal));
    }
    return hres;
}

static HRESULT WINAPI MMDevPropStore_SetValue(IPropertyStore *iface, REFPROPERTYKEY key, REFPROPVARIANT pv)
{
    MMDevPropStore *This = impl_from_IPropertyStore(iface);
    TRACE("(%p)->(\"%s,%lu\", %p)\n", This, key ? debugstr_guid(&key->fmtid) : NULL, key ? key->pid : 0, pv);

    if (!key || !pv)
        return E_POINTER;

    if (This->access != STGM_WRITE
        && This->access != STGM_READWRITE)
        return STG_E_ACCESSDENIED;
    if (This->parent->flow == eRender && IsEqualPropertyKey(*key, PKEY_AudioEndpoint_PhysicalSpeakers) &&
        (pv->vt == VT_EMPTY || (drvs.endpoint_notifications && pv->vt == VT_UI4)))
    {
        PROPVARIANT value = {VT_EMPTY};
        DWORD manual = pv->vt != VT_EMPTY;
        HANDLE mutex;
        WCHAR guid[39];
        HRESULT hr = S_OK;

        if (!(mutex = lock_endpoint_registration())) return E_FAIL;
        if (!manual) hr = get_driver_prop_value(&This->parent->devguid, key, &value);
        if (SUCCEEDED(hr)) hr = MMDevice_SetPropValue(&This->parent->devguid, eRender, key, manual ? pv : &value);
        if (SUCCEEDED(hr) && drvs.endpoint_notifications)
        {
            LONG ret;
            StringFromGUID2(&This->parent->devguid, guid, ARRAY_SIZE(guid));
            ret = RegSetKeyValueW(key_render, guid, manual_speakers, REG_DWORD, &manual, sizeof(manual));
            hr = HRESULT_FROM_WIN32(ret);
        }
        PropVariantClear(&value);
        unlock_endpoint_registration(mutex);
        return hr;
    }
    return MMDevice_SetPropValue(&This->parent->devguid, This->parent->flow, key, pv);
}

static HRESULT WINAPI MMDevPropStore_Commit(IPropertyStore *iface)
{
    MMDevPropStore *This = impl_from_IPropertyStore(iface);
    TRACE("(%p)\n", iface);

    if (This->access != STGM_WRITE
        && This->access != STGM_READWRITE)
        return STG_E_ACCESSDENIED;

    /* Does nothing - for mmdevapi, the propstore values are written on SetValue,
     * not on Commit. */

    return S_OK;
}

static const IPropertyStoreVtbl MMDevPropVtbl =
{
    MMDevPropStore_QueryInterface,
    MMDevPropStore_AddRef,
    MMDevPropStore_Release,
    MMDevPropStore_GetCount,
    MMDevPropStore_GetAt,
    MMDevPropStore_GetValue,
    MMDevPropStore_SetValue,
    MMDevPropStore_Commit
};


/* Property bag for IBaseFilter activation */
static HRESULT WINAPI PB_QueryInterface(IPropertyBag *iface, REFIID riid, void **ppv)
{
    ERR("Should not be called\n");
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI PB_AddRef(IPropertyBag *iface)
{
    ERR("Should not be called\n");
    return 2;
}

static ULONG WINAPI PB_Release(IPropertyBag *iface)
{
    ERR("Should not be called\n");
    return 1;
}

static HRESULT WINAPI PB_Read(IPropertyBag *iface, LPCOLESTR name, VARIANT *var, IErrorLog *log)
{
    IPropertyBagImpl *This = impl_from_IPropertyBag(iface);
    TRACE("Trying to read %s, type %u\n", debugstr_w(name), var->vt);
    if (!lstrcmpW(name, L"DSGuid"))
    {
        WCHAR guidstr[39];
        StringFromGUID2(&This->devguid, guidstr,ARRAY_SIZE(guidstr));
        var->vt = VT_BSTR;
        var->bstrVal = SysAllocString(guidstr);
        return S_OK;
    }
    ERR("Unknown property '%s' queried\n", debugstr_w(name));
    return E_FAIL;
}

static HRESULT WINAPI PB_Write(IPropertyBag *iface, LPCOLESTR name, VARIANT *var)
{
    ERR("Should not be called\n");
    return E_FAIL;
}

static const IPropertyBagVtbl PB_Vtbl =
{
    PB_QueryInterface,
    PB_AddRef,
    PB_Release,
    PB_Read,
    PB_Write
};

static HRESULT WINAPI Connector_QueryInterface(IConnector *iface, REFIID riid, void **ppv)
{
    IConnectorImpl *This = impl_from_IConnector(iface);
    TRACE("(%p)->(%s, %p)\n", This, debugstr_guid(riid), ppv);

    if (!ppv)
        return E_POINTER;

    if (IsEqualIID(riid, &IID_IUnknown) ||
        IsEqualIID(riid, &IID_IConnector))
        *ppv = &This->IConnector_iface;
    else {
        *ppv = NULL;
        return E_NOINTERFACE;
    }

    IUnknown_AddRef((IUnknown *)*ppv);

    return S_OK;
}

static ULONG WINAPI Connector_AddRef(IConnector *iface)
{
    IConnectorImpl *This = impl_from_IConnector(iface);
    ULONG ref = InterlockedIncrement(&This->ref);
    TRACE("(%p) new ref %lu\n", This, ref);
    return ref;
}

static ULONG WINAPI Connector_Release(IConnector *iface)
{
    IConnectorImpl *This = impl_from_IConnector(iface);
    ULONG ref = InterlockedDecrement(&This->ref);
    TRACE("(%p) new ref %lu\n", This, ref);

    if (!ref)
        HeapFree(GetProcessHeap(), 0, This);

    return ref;
}

static HRESULT WINAPI Connector_GetType(
    IConnector *This,
    ConnectorType *pType)
{
    FIXME("(%p) - partial stub\n", This);
    *pType = Physical_Internal;
    return S_OK;
}

static HRESULT WINAPI Connector_GetDataFlow(
    IConnector *This,
    DataFlow *pFlow)
{
    FIXME("(%p) - stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI Connector_ConnectTo(
    IConnector *This,
    IConnector *pConnectTo)
{
    FIXME("(%p) - stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI Connector_Disconnect(
    IConnector *This)
{
    FIXME("(%p) - stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI Connector_IsConnected(
    IConnector *This,
    BOOL *pbConnected)
{
    FIXME("(%p) - stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI Connector_GetConnectedTo(
    IConnector *This,
    IConnector **ppConTo)
{
    FIXME("(%p) - stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI Connector_GetConnectorIdConnectedTo(
    IConnector *This,
    LPWSTR *ppwstrConnectorId)
{
    FIXME("(%p) - stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI Connector_GetDeviceIdConnectedTo(
    IConnector *This,
    LPWSTR *ppwstrDeviceId)
{
    FIXME("(%p) - stub\n", This);
    return E_NOTIMPL;
}

static const IConnectorVtbl Connector_Vtbl =
{
    Connector_QueryInterface,
    Connector_AddRef,
    Connector_Release,
    Connector_GetType,
    Connector_GetDataFlow,
    Connector_ConnectTo,
    Connector_Disconnect,
    Connector_IsConnected,
    Connector_GetConnectedTo,
    Connector_GetConnectorIdConnectedTo,
    Connector_GetDeviceIdConnectedTo,
};

HRESULT Connector_Create(IConnector **ppv)
{
    IConnectorImpl *This;

    This = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*This));
    if (!This)
        return E_OUTOFMEMORY;

    This->IConnector_iface.lpVtbl = &Connector_Vtbl;
    This->ref = 1;

    *ppv = &This->IConnector_iface;

    return S_OK;
}

static HRESULT WINAPI DT_QueryInterface(IDeviceTopology *iface, REFIID riid, void **ppv)
{
    IDeviceTopologyImpl *This = impl_from_IDeviceTopology(iface);
    TRACE("(%p)->(%s, %p)\n", This, debugstr_guid(riid), ppv);

    if (!ppv)
        return E_POINTER;

    if (IsEqualIID(riid, &IID_IUnknown) ||
        IsEqualIID(riid, &IID_IDeviceTopology))
        *ppv = &This->IDeviceTopology_iface;
    else {
        *ppv = NULL;
        return E_NOINTERFACE;
    }

    IUnknown_AddRef((IUnknown *)*ppv);

    return S_OK;
}

static ULONG WINAPI DT_AddRef(IDeviceTopology *iface)
{
    IDeviceTopologyImpl *This = impl_from_IDeviceTopology(iface);
    ULONG ref = InterlockedIncrement(&This->ref);
    TRACE("(%p) new ref %lu\n", This, ref);
    return ref;
}

static ULONG WINAPI DT_Release(IDeviceTopology *iface)
{
    IDeviceTopologyImpl *This = impl_from_IDeviceTopology(iface);
    ULONG ref = InterlockedDecrement(&This->ref);
    TRACE("(%p) new ref %lu\n", This, ref);

    if (!ref)
        HeapFree(GetProcessHeap(), 0, This);

    return ref;
}

static HRESULT WINAPI DT_GetConnectorCount(IDeviceTopology *This,
                                           UINT *pCount)
{
    FIXME("(%p)->(%p) - partial stub\n", This, pCount);

    if (!pCount)
        return E_POINTER;

    *pCount = 1;
    return S_OK;
}

static HRESULT WINAPI DT_GetConnector(IDeviceTopology *This,
                                      UINT nIndex,
                                      IConnector **ppConnector)
{
    FIXME("(%p)->(%u, %p) - partial stub\n", This, nIndex, ppConnector);

    if (nIndex == 0)
    {
        return Connector_Create(ppConnector);
    }

    return E_INVALIDARG;
}

static HRESULT WINAPI DT_GetSubunitCount(IDeviceTopology *This,
                                         UINT *pCount)
{
    FIXME("(%p)->(%p) - stub\n", This, pCount);
    return E_NOTIMPL;
}

static HRESULT WINAPI DT_GetSubunit(IDeviceTopology *This,
                                    UINT nIndex,
                                    ISubUnit **ppConnector)
{
    FIXME("(%p)->(%u, %p) - stub\n", This, nIndex, ppConnector);
    return E_NOTIMPL;
}

static HRESULT WINAPI DT_GetPartById(IDeviceTopology *This,
                                     UINT nId,
                                     IPart **ppPart)
{
    FIXME("(%p)->(%u, %p) - stub\n", This, nId, ppPart);
    return E_NOTIMPL;
}

static HRESULT WINAPI DT_GetDeviceId(IDeviceTopology *This,
                                     LPWSTR *ppwstrDeviceId)
{
    FIXME("(%p)->(%p) - stub\n", This, ppwstrDeviceId);
    return E_NOTIMPL;
}

static HRESULT WINAPI DT_GetSignalPath(IDeviceTopology *This,
                                       IPart *pIPartFrom,
                                       IPart *pIPartTo,
                                       BOOL bRejectMixedPaths,
                                       IPartsList **ppParts)
{
    FIXME("(%p)->(%p, %p, %s, %p) - stub\n",
          This, pIPartFrom, pIPartTo, bRejectMixedPaths ? "TRUE" : "FALSE", ppParts);
    return E_NOTIMPL;
}

static const IDeviceTopologyVtbl DeviceTopology_Vtbl =
{
    DT_QueryInterface,
    DT_AddRef,
    DT_Release,
    DT_GetConnectorCount,
    DT_GetConnector,
    DT_GetSubunitCount,
    DT_GetSubunit,
    DT_GetPartById,
    DT_GetDeviceId,
    DT_GetSignalPath,
};

static HRESULT DeviceTopology_Create(IMMDevice *device, IDeviceTopology **ppv)
{
    IDeviceTopologyImpl *This;

    This = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*This));
    if (!This)
        return E_OUTOFMEMORY;

    This->IDeviceTopology_iface.lpVtbl = &DeviceTopology_Vtbl;
    This->ref = 1;

    *ppv = &This->IDeviceTopology_iface;

    return S_OK;
}
