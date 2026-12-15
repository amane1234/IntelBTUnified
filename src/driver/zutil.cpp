//
//  zutil.c
//  itlwm
//
//  Created by qcwap on 2020/9/4.
//  Copyright © 2020 钟先耀. All rights reserved.
//

#include <zutil.h>
extern "C" {
    // The header is 16 bytes so that what zlib gets is 16-byte aligned (IOMalloc is).
    typedef struct z_mem
    {
        UInt32 alloc_size;
        UInt32 pad[3];
        UInt8 data[0];
    } z_mem;
    
    void *zcalloc(void *opaque, uint items, uint size)
    {
        z_mem* zmem = NULL;
        
        if (size != 0 && items > (UINT32_MAX - sizeof(z_mem)) / size)
            return NULL;
        UInt32 allocSize = items * size + sizeof(z_mem);
        
        zmem = (z_mem*)IOMalloc(allocSize);
        if (!zmem)
            return NULL;
        zmem->alloc_size = allocSize;
        return (void*)zmem->data;
    }
    
    void zcfree(void *opaque, void *ptr)
    {
        if (!ptr)
            return;
        z_mem* zmem = (z_mem*)((UInt8 *)ptr - sizeof(z_mem));
        IOFree((void*)zmem, zmem->alloc_size);
    }
}
