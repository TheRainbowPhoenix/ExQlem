/* SPDX-License-Identifier: GPL-2.0-or-later
 * Experimental ExQlem TCG plugin: uses only public QEMU plugin v5 APIs.
 * All physical accesses happen on the vCPU callback thread. DSP workers
 * never touch QEMU state directly. One SH vCPU only; no migration support.
 */
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "qemu-plugin.h"
QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
static PyObject *ctl, *tick_fn, *store_fn, *close_fn;
static uint64_t ticks;
static uint64_t tick_quantum=8192;
static bool failed;
static PyObject *read_phys(PyObject *self, PyObject *args) {
    unsigned long long addr; unsigned int n;
    if (!PyArg_ParseTuple(args,"KI",&addr,&n)) return NULL;
    if (!n || n > 0x40000) return PyErr_Format(PyExc_ValueError,"invalid physical read length");
    GByteArray *b=g_byte_array_new();
    int rc=qemu_plugin_read_memory_hwaddr(addr,b,n);
    PyObject *r=rc==QEMU_PLUGIN_HWADDR_OPERATION_OK?PyBytes_FromStringAndSize((char*)b->data,n):PyErr_Format(PyExc_OSError,"physical read %llx + %x: %d",addr,n,rc);
    g_byte_array_unref(b);return r;
}
static PyObject *write_phys(PyObject *self, PyObject *args) {
    unsigned long long addr;const char *p;Py_ssize_t n;
    if(!PyArg_ParseTuple(args,"Ky#",&addr,&p,&n))return NULL;
    if(n<=0 || n>0x40000)return PyErr_Format(PyExc_ValueError,"invalid physical write length");
    GByteArray *b=g_byte_array_new();g_byte_array_append(b,(const unsigned char*)p,n);
    int rc=qemu_plugin_write_memory_hwaddr(addr,b);g_byte_array_unref(b);
    if(rc!=QEMU_PLUGIN_HWADDR_OPERATION_OK)return PyErr_Format(PyExc_OSError,"physical write %llx + %zx: %d",addr,n,rc);
    Py_RETURN_NONE;
}
static PyMethodDef methods[]={{"read",read_phys,METH_VARARGS,NULL},{"write",write_phys,METH_VARARGS,NULL},{NULL,NULL,0,NULL}};
static struct PyModuleDef mod={PyModuleDef_HEAD_INIT,"qemu_phys",NULL,-1,methods};
static PyObject *init_mod(void){return PyModule_Create(&mod);}
static void done(PyObject *r){if(!r){PyErr_Print();failed=true;fprintf(stderr,"SPU plugin disabled by exception\n");}else Py_DECREF(r);}
static void tb_cb(unsigned cpu,void *opaque){
    if(failed)return;
    ticks+=(uintptr_t)opaque;
    if(ticks<tick_quantum)return;
    uint64_t n=ticks;ticks=0;
    PyGILState_STATE g=PyGILState_Ensure();done(PyObject_CallFunction(tick_fn,"K",(unsigned long long)n));PyGILState_Release(g);
}
static void mem_cb(unsigned cpu,qemu_plugin_meminfo_t info,uint64_t addr,void *opaque){
    if(failed)return;
    uint32_t a=addr;
    if((a&0x1fffff00u)==0x04150000u)a&=0x1fffffffu;
    else if(a<0xfe200000u || a>=0xfe400000u)return;
    unsigned n=1u<<qemu_plugin_mem_size_shift(info);
    if(n>4)return;
    qemu_plugin_mem_value v=qemu_plugin_mem_get_value(info);
    uint32_t x=n==1?v.data.u8:n==2?v.data.u16:v.data.u32;
    PyGILState_STATE g=PyGILState_Ensure();
    done(PyObject_CallFunction(store_fn,"III",a,n,x));PyGILState_Release(g);
}
static void trans(qemu_plugin_id_t id,struct qemu_plugin_tb *tb){
    size_t n=qemu_plugin_tb_n_insns(tb);
    qemu_plugin_register_vcpu_tb_exec_cb(tb,tb_cb,QEMU_PLUGIN_CB_NO_REGS,(void*)n);
    for(size_t i=0;i<n;i++)qemu_plugin_register_vcpu_mem_cb(qemu_plugin_tb_get_insn(tb,i),mem_cb,QEMU_PLUGIN_CB_NO_REGS,QEMU_PLUGIN_MEM_W,NULL);
}
static void close_cb(qemu_plugin_id_t id,void *opaque){
    PyGILState_STATE g=PyGILState_Ensure();done(PyObject_CallNoArgs(close_fn));PyGILState_Release(g);
}
QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id,const qemu_info_t *info,int argc,char **argv){
    if(!info->system_emulation||strcmp(info->target_name,"sh4eb")){fprintf(stderr,"SPU plugin requires sh4eb system emulation\n");return -1;}
    const char *quantum=getenv("SPU_TB_QUANTUM");
    if(quantum){char *end;unsigned long q=strtoul(quantum,&end,10);if(*end||q<1||q>65536)return -1;tick_quantum=q;}
    const char *path=".";for(int i=0;i<argc;i++)if(!strncmp(argv[i],"path=",5))path=argv[i]+5;else return -1;
    /* Python extension imports need the CPython symbol table global. */
    if(!dlopen("libpython" PY_VERSION ".so",RTLD_NOW|RTLD_GLOBAL)) {
        char soname[40];snprintf(soname,sizeof(soname),"libpython%d.%d.so.1.0",PY_MAJOR_VERSION,PY_MINOR_VERSION);
        if(!dlopen(soname,RTLD_NOW|RTLD_GLOBAL)){fprintf(stderr,"%s\n",dlerror());return -1;}
    }
    if(PyImport_AppendInittab("qemu_phys",init_mod)<0)return -1;
    Py_Initialize();PyObject *sys=PyImport_ImportModule("sys"),*p=PyUnicode_FromString(path);PyList_Insert(PyObject_GetAttrString(sys,"path"),0,p);Py_DECREF(p);Py_DECREF(sys);
    PyObject *m=PyImport_ImportModule("spu_device");if(!m){PyErr_Print();return -1;}
    ctl=PyObject_CallMethod(m,"Controller",NULL);Py_DECREF(m);if(!ctl){PyErr_Print();return -1;}
    tick_fn=PyObject_GetAttrString(ctl,"tick");store_fn=PyObject_GetAttrString(ctl,"store");close_fn=PyObject_GetAttrString(ctl,"close");
    PyEval_SaveThread();qemu_plugin_register_vcpu_tb_trans_cb(id,trans);qemu_plugin_register_atexit_cb(id,close_cb,NULL);return 0;
}
