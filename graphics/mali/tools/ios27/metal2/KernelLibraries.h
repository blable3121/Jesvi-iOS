// KernelLibraries.h: libraries made from Metal source and by stitching, and what their functions say about themselves, for the
// Metal frontend (Starbite, iOS 27 port). Objective-C++, ARC. Everything here is installed at run time by NBKInstall() onto the
// frontend's classes; nothing changes for a process in which it is not called. The switch is SWEET_MTL2_KERNEL_LIBS in mtl2-env, whose value lists
// the processes that get it, in the syntax of mtl2-clients (NBKListed below); unset, no process does.
//
// Why: Core Image compiles its kernels from Metal source (newLibraryWithSource:), asks each function for -returnType and
// -arguments, joins kernels into one function with a stitched library, and makes a pipeline from that. Before this file a
// source library on our device was the base class's own object, whose functions answer nil to both questions (a trap in
// +[CIKernel kernelsWithString:]), and stitched libraries were refused.
//
// What is ours and what is not. Metal source becomes AIR in the system's Metal language front end, which the base class of every
// Metal device (_MTLDevice) asks for, and which knows nothing of a GPU; a stitching graph becomes one AIR module the same way. No
// GPU compiler of anybody else is used, asked for or loaded: from the base class's library we take the AIR and nothing else, and
// make our own library from it (the same NBLibrary a .metallib from disk gives, compiled by our own back ends), with our own
// function objects. Their reflection is read from that AIR by AirReflect.h. The base class's library object is kept beside ours
// only to hand its functions back to the front end when a stitching graph names them.
#pragma once
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include "AirReflect.h"
#include "mtl2_clients.h"

// ---------------------------------------------------------------- reflection objects
// Subclasses of Metal's public type classes whose values come from AirReflect; an argument is a binding.
@interface NBKType : MTLType { @public MTLDataType _nbkDataType; } @end
@implementation NBKType
- (MTLDataType)dataType {return _nbkDataType;}
- (NSString *)description {return [NSString stringWithFormat:@"<NBKType dataType %lu>",(unsigned long)_nbkDataType];}
@end

@interface NBKTextureType : MTLTextureReferenceType { @public MTLDataType _nbkTexel; MTLTextureType _nbkTextureType; MTLBindingAccess _nbkAccess; BOOL _nbkDepth; } @end
@implementation NBKTextureType
- (MTLDataType)dataType {return MTLDataTypeTexture;}
- (MTLDataType)textureDataType {return _nbkTexel;}
- (MTLTextureType)textureType {return _nbkTextureType;}
- (MTLBindingAccess)access {return _nbkAccess;}
- (BOOL)isDepthTexture {return _nbkDepth;}
@end

static MTLType *NBKMakeType(const airreflect::Type &t);

@interface NBKPointerType : MTLPointerType { @public airreflect::Type _nbk; } @end
@implementation NBKPointerType
- (MTLDataType)dataType {return MTLDataTypePointer;}
- (MTLDataType)elementType {return _nbk.element?(MTLDataType)_nbk.element->dataType:MTLDataTypeNone;}
- (MTLBindingAccess)access {return MTLBindingAccessReadOnly;}
- (NSUInteger)alignment {return _nbk.element?(NSUInteger)_nbk.element->align:0;}
- (NSUInteger)dataSize {return _nbk.element?(NSUInteger)_nbk.element->size:0;}
- (BOOL)elementIsArgumentBuffer {return NO;}
- (MTLStructType *)elementStructType {return _nbk.element && _nbk.element->kind==airreflect::Type::Struct?(MTLStructType *)NBKMakeType(*_nbk.element):nil;}
- (MTLArrayType *)elementArrayType {return _nbk.element && _nbk.element->kind==airreflect::Type::Array?(MTLArrayType *)NBKMakeType(*_nbk.element):nil;}
@end

@interface NBKArrayType : MTLArrayType { @public airreflect::Type _nbk; } @end
@implementation NBKArrayType
- (MTLDataType)dataType {return MTLDataTypeArray;}
- (MTLDataType)elementType {return (MTLDataType)_nbk.element->dataType;}
- (NSUInteger)arrayLength {return (NSUInteger)_nbk.count;}
- (NSUInteger)stride {return (NSUInteger)_nbk.element->size;}
- (NSUInteger)argumentIndexStride {return 0;}
- (MTLStructType *)elementStructType {return _nbk.element->kind==airreflect::Type::Struct?(MTLStructType *)NBKMakeType(*_nbk.element):nil;}
- (MTLArrayType *)elementArrayType {return _nbk.element->kind==airreflect::Type::Array?(MTLArrayType *)NBKMakeType(*_nbk.element):nil;}
- (MTLTextureReferenceType *)elementTextureReferenceType {return _nbk.element->kind==airreflect::Type::Texture?(MTLTextureReferenceType *)NBKMakeType(*_nbk.element):nil;}
- (MTLPointerType *)elementPointerType {return _nbk.element->kind==airreflect::Type::Pointer?(MTLPointerType *)NBKMakeType(*_nbk.element):nil;}
@end

@interface NBKStructMember : MTLStructMember { @public airreflect::Member _nbk; } @end
@implementation NBKStructMember
- (NSString *)name {return [NSString stringWithUTF8String:_nbk.name.c_str()];}
- (NSUInteger)offset {return (NSUInteger)_nbk.offset;}
- (MTLDataType)dataType {return (MTLDataType)_nbk.type->dataType;}
- (NSUInteger)argumentIndex {return 0;}
- (MTLStructType *)structType {return _nbk.type->kind==airreflect::Type::Struct?(MTLStructType *)NBKMakeType(*_nbk.type):nil;}
- (MTLArrayType *)arrayType {return _nbk.type->kind==airreflect::Type::Array?(MTLArrayType *)NBKMakeType(*_nbk.type):nil;}
- (MTLTextureReferenceType *)textureReferenceType {return _nbk.type->kind==airreflect::Type::Texture?(MTLTextureReferenceType *)NBKMakeType(*_nbk.type):nil;}
- (MTLPointerType *)pointerType {return _nbk.type->kind==airreflect::Type::Pointer?(MTLPointerType *)NBKMakeType(*_nbk.type):nil;}
- (MTLType *)dataTypeDescription {return NBKMakeType(*_nbk.type);}
@end

@interface NBKStructType : MTLStructType { @public airreflect::Type _nbk; NSArray<MTLStructMember *> *_nbkMembers; } @end
@implementation NBKStructType
- (MTLDataType)dataType {return MTLDataTypeStruct;}
- (NSString *)typeName {return [NSString stringWithUTF8String:_nbk.typeName.c_str()];}
- (NSArray<MTLStructMember *> *)members {
 @synchronized(self) {
  if(!_nbkMembers) {
   NSMutableArray *a=[NSMutableArray array];
   for(const auto &m:_nbk.members){NBKStructMember *o=[NBKStructMember new];o->_nbk=m;[a addObject:o];}
   _nbkMembers=[a copy];
  }
  return _nbkMembers;
 }
}
- (MTLStructMember *)memberByName:(NSString *)name {
 for(MTLStructMember *m in self.members)if([m.name isEqualToString:name])return m;
 return nil;
}
@end

static MTLType *NBKMakeType(const airreflect::Type &t) {
 using airreflect::Type;
 switch(t.kind) {
 case Type::Struct: {NBKStructType *o=[NBKStructType new];o->_nbk=t;return o;}
 case Type::Array: {NBKArrayType *o=[NBKArrayType new];o->_nbk=t;return o;}
 case Type::Pointer: {NBKPointerType *o=[NBKPointerType new];o->_nbk=t;return o;}
 case Type::Texture: {
  NBKTextureType *o=[NBKTextureType new];
  static const struct {const char *kind;MTLTextureType type;} kinds[]={
   {"1d",MTLTextureType1D},{"1d_array",MTLTextureType1DArray},{"2d",MTLTextureType2D},{"2d_array",MTLTextureType2DArray},
   {"2d_ms",MTLTextureType2DMultisample},{"cube",MTLTextureTypeCube},{"cube_array",MTLTextureTypeCubeArray},{"3d",MTLTextureType3D},
   {"2d_ms_array",MTLTextureType2DMultisampleArray},{"buffer",MTLTextureTypeTextureBuffer}};
  const std::string &k=t.textureKind;
  const size_t under=k.find('_');
  const std::string shape=under==std::string::npos?k:k.substr(under+1);
  o->_nbkDepth=k.compare(0,6,"depth_")==0;o->_nbkTextureType=MTLTextureType2D;
  for(const auto &e:kinds)if(shape==e.kind)o->_nbkTextureType=e.type;
  o->_nbkTexel=t.element?(MTLDataType)t.element->dataType:MTLDataTypeNone;
  o->_nbkAccess=t.access=="write"?MTLBindingAccessWriteOnly:t.access=="read_write"?MTLBindingAccessReadWrite:MTLBindingAccessReadOnly;
  return o;}
 case Type::Sampler: return nil;   // a sampler argument has no type description on a real device
 default: {NBKType *o=[NBKType new];o->_nbkDataType=(MTLDataType)t.dataType;return o;}
 }
}

// One argument of a visible function. A real device answers these as bindings that are not bound to anything: index 0, not used.
@interface NBKArgument : NSObject <MTLBinding> { @public airreflect::Argument _nbk; MTLType *_nbkType; } @end
@implementation NBKArgument
- (NSString *)name {return [NSString stringWithUTF8String:_nbk.name.c_str()];}
- (MTLBindingType)type {return (MTLBindingType)_nbk.argType;}
- (MTLBindingAccess)access {return MTLBindingAccessReadOnly;}
- (NSUInteger)index {return 0;}
- (BOOL)isUsed {return NO;}
- (BOOL)isArgument {return NO;}
- (BOOL)isActive {return NO;}
- (NSUInteger)arrayLength {return 0;}
- (MTLType *)dataTypeDescription {@synchronized(self){if(!_nbkType)_nbkType=NBKMakeType(_nbk.type);return _nbkType;}}
- (MTLDataType)dataType {return (MTLDataType)_nbk.type.dataType;}
- (MTLTextureType)textureType {MTLType *t=self.dataTypeDescription;return [t isKindOfClass:[NBKTextureType class]]?((NBKTextureType *)t)->_nbkTextureType:MTLTextureType2D;}
- (MTLDataType)textureDataType {MTLType *t=self.dataTypeDescription;return [t isKindOfClass:[NBKTextureType class]]?((NBKTextureType *)t)->_nbkTexel:MTLDataTypeNone;}
- (BOOL)isDepthTexture {MTLType *t=self.dataTypeDescription;return [t isKindOfClass:[NBKTextureType class]] && ((NBKTextureType *)t)->_nbkDepth;}
- (NSString *)description {return [NSString stringWithFormat:@"<NBKArgument %s type %u dataType %u>",_nbk.name.c_str(),_nbk.argType,_nbk.type.dataType];}
@end

static MTLType *NBKReturnType(const airreflect::Function &f) {
 if(!f.stitchable)return nil;
 NBKType *o=(NBKType *)NBKMakeType(f.returnType);
 return o;
}
static NSArray *NBKArguments(const airreflect::Function &f) {
 NSMutableArray *a=[NSMutableArray array];
 for(const auto &arg:f.arguments){NBKArgument *o=[NBKArgument new];o->_nbk=arg;[a addObject:o];}
 return [a copy];
}

// ---------------------------------------------------------------- where a library came from
typedef void (*NBKLogger)(NSString *line);
static NBKLogger gNBKLog;
#define NBKLOG(...) do{if(gNBKLog)gNBKLog([NSString stringWithFormat:__VA_ARGS__]);}while(0)

// A library's bytes (a .metallib) and, when it was made by the front end or is needed by it, the base class's object over them.
@interface NBKSource : NSObject
@property(strong) NSData *data;
@property(strong) id frontEndLibrary;
@end
@implementation NBKSource
@end

// What a function object of ours knows through this file.
@interface NBKFunctionInfo : NSObject { @public bool _looked; }
@property(strong) NBKSource *source;
@property(copy) NSString *name;
@property(strong) MTLType *returnType;
@property(strong) NSArray *arguments;
@end
@implementation NBKFunctionInfo
- (void)look {
 @synchronized(self) {
  if(_looked)return;
  _looked=true;
  std::vector<airreflect::Function> found;std::string error;
  NSData *d=self.source.data;
  if(!d || !airreflect::reflectLibrary(d.bytes,d.length,found,error,self.name.UTF8String)){NBKLOG(@"kernel-libs: %@: reflection refused: %s",self.name,error.c_str());return;}
  if(found.empty())return;   // not a visible function: nothing to say, as on a real device
  self.returnType=NBKReturnType(found[0]);self.arguments=found[0].stitchable?NBKArguments(found[0]):@[];
 }
}
@end

static char gNBKSourceKey,gNBKInfoKey;
static NBKSource *NBKSourceOf(id library) {return library?objc_getAssociatedObject(library,&gNBKSourceKey):nil;}
static NBKFunctionInfo *NBKInfoOf(id function) {return function?objc_getAssociatedObject(function,&gNBKInfoKey):nil;}

static Class gNBKBase;            // _MTLDevice
static Class gNBKDeviceClass;
typedef id (*NBKNew2)(id,SEL,id,NSError **) __attribute__((ns_returns_retained));
typedef id (*NBKNew3)(id,SEL,id,id,NSError **) __attribute__((ns_returns_retained));
typedef id (*NBKNew1)(id,SEL,id) __attribute__((ns_returns_retained));
typedef id (*NBKMake5)(id,SEL,id,id,NSUInteger,id,NSError **) __attribute__((ns_returns_retained));

static NSError *NBKError(NSString *text) {
 return [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:1 userInfo:@{NSLocalizedDescriptionKey:text}];
}

// The .metallib of a library object of the base class: written by the object itself to a scratch file, read back, removed.
static NSData *NBKBytesOfFrontEndLibrary(id library,NSError **error) {
 SEL serialize=NSSelectorFromString(@"serializeToURL:error:");
 if(![library respondsToSelector:serialize]){if(error)*error=NBKError(@"the front end's library cannot be written out");return nil;}
 static std::atomic<unsigned> serial{0};
 NSString *path=[NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"nbk-%d-%u.metallib",getpid(),serial++]];
 NSURL *url=[NSURL fileURLWithPath:path];
 NSError *e=nil;
 BOOL ok=((BOOL(*)(id,SEL,id,NSError **))objc_msgSend)(library,serialize,url,&e);
 NSData *data=ok?[NSData dataWithContentsOfFile:path options:0 error:&e]:nil;
 unlink(path.fileSystemRepresentation);
 if(!data && error)*error=e?:NBKError(@"the front end's library could not be written out");
 return data;
}

// Our library over the AIR of a library the front end made.
static id NBKAdopt(id device,id frontEndLibrary,NSError **error) __attribute__((ns_returns_retained));
static id NBKAdopt(id device,id frontEndLibrary,NSError **error) {
 NSData *data=NBKBytesOfFrontEndLibrary(frontEndLibrary,error);
 if(!data)return nil;
 dispatch_data_t dd=dispatch_data_create(data.bytes,data.length,nil,DISPATCH_DATA_DESTRUCTOR_DEFAULT);
 id library=[(id<MTLDevice>)device newLibraryWithData:dd error:error];   // the frontend's own: hooked below, so the source is attached
 if(!library)return nil;
 NBKSource *source=NBKSourceOf(library);
 if(!source){source=[NBKSource new];source.data=data;objc_setAssociatedObject(library,&gNBKSourceKey,source,OBJC_ASSOCIATION_RETAIN);}
 source.frontEndLibrary=frontEndLibrary;
 return library;
}

// ---- hooks on the device class
static IMP gNBKOrigData,gNBKOrigFile;
static id nbk_newLibraryWithData(id self,SEL _cmd,dispatch_data_t data,NSError **error) __attribute__((ns_returns_retained));
static id nbk_newLibraryWithData(id self,SEL _cmd,dispatch_data_t data,NSError **error) {
 id library=((NBKNew2)gNBKOrigData)(self,_cmd,data,error);
 if(library && data) {
  const void *bytes=nullptr;size_t size=0;
  dispatch_data_t mapped=dispatch_data_create_map(data,&bytes,&size);
  NBKSource *source=[NBKSource new];
  source.data=[[NSData alloc] initWithBytesNoCopy:(void *)bytes length:size deallocator:^(void *,NSUInteger){(void)mapped;}];
  objc_setAssociatedObject(library,&gNBKSourceKey,source,OBJC_ASSOCIATION_RETAIN);
 }
 return library;
}
static id nbk_newLibraryWithFile(id self,SEL _cmd,NSString *path,NSError **error) __attribute__((ns_returns_retained));
static id nbk_newLibraryWithFile(id self,SEL _cmd,NSString *path,NSError **error) {
 id library=((NBKNew2)gNBKOrigFile)(self,_cmd,path,error);
 if(library && path) {
  NBKSource *source=[NBKSource new];
  source.data=[NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil];
  objc_setAssociatedObject(library,&gNBKSourceKey,source,OBJC_ASSOCIATION_RETAIN);
 }
 return library;
}
static id nbk_newLibraryWithSource(id self,SEL _cmd,NSString *text,MTLCompileOptions *options,NSError **error) __attribute__((ns_returns_retained));
static id nbk_newLibraryWithSource(id self,SEL _cmd,NSString *text,MTLCompileOptions *options,NSError **error) {
 IMP base=class_getMethodImplementation(gNBKBase,_cmd);
 NSError *e=nil;
 id made=((NBKNew3)base)(self,_cmd,text,options,&e);   // Metal source -> AIR, in the system's language front end
 if(!made){NBKLOG(@"kernel-libs: source library refused by the front end: %@",e.localizedDescription);if(error)*error=e;return nil;}
 id library=NBKAdopt(self,made,&e);
 NBKLOG(@"kernel-libs: source library (%lu chars) -> %@ functions %@%@",(unsigned long)text.length,library?@"ours":@"REFUSED",
        [[made functionNames] componentsJoinedByString:@" "],library?@"":[@": " stringByAppendingString:e.localizedDescription?:@"?"]);
 if(error)*error=library?nil:e;
 return library;
}
static void nbk_newLibraryWithSourceAsync(id self,SEL _cmd,NSString *text,MTLCompileOptions *options,void (^handler)(id<MTLLibrary>,NSError *)) {
 handler=[handler copy];
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
  NSError *e=nil;
  id library=nbk_newLibraryWithSource(self,@selector(newLibraryWithSource:options:error:),text,options,&e);
  if(handler)handler(library,e);
 });
}

// The front end's function for one of ours: the same function in the base class's library over the same bytes.
static id NBKFrontEndFunction(id device,id function,NSError **error) {
 NBKFunctionInfo *info=NBKInfoOf(function);
 NBKSource *source=info.source;
 if(!source.data){if(error)*error=NBKError([NSString stringWithFormat:@"function %@ is not from a library this device made",[function name]]);return nil;}
 @synchronized(source) {
  if(!source.frontEndLibrary) {
   SEL sel=@selector(newLibraryWithData:error:);
   dispatch_data_t dd=dispatch_data_create(source.data.bytes,source.data.length,nil,DISPATCH_DATA_DESTRUCTOR_DEFAULT);
   source.frontEndLibrary=((NBKNew2)class_getMethodImplementation(gNBKBase,sel))(device,sel,dd,error);
   if(!source.frontEndLibrary)return nil;
  }
 }
 id f=[source.frontEndLibrary newFunctionWithName:info.name];
 if(!f && error)*error=NBKError([NSString stringWithFormat:@"the front end has no function %@",info.name]);
 return f;
}
static id nbk_newStitchedLibrary(id self,SEL _cmd,MTLStitchedLibraryDescriptor *descriptor,NSError **error) __attribute__((ns_returns_retained));
static id nbk_newStitchedLibrary(id self,SEL _cmd,MTLStitchedLibraryDescriptor *descriptor,NSError **error) {
 Method baseMethod=class_getInstanceMethod(gNBKBase,_cmd);
 if(!baseMethod){if(error)*error=NBKError(@"stitched libraries: the base device has no such request");return nil;}
 // The base class answers one of the two selectors by sending the other to the device: that inner request already carries the
 // front end's functions and its result is adopted by the outer one.
 static thread_local unsigned inside;
 if(inside)return ((NBKNew2)method_getImplementation(baseMethod))(self,_cmd,descriptor,error);
 struct Inside {Inside(){inside++;}~Inside(){inside--;}} within;
 NSError *e=nil;
 MTLStitchedLibraryDescriptor *copy=[descriptor copy];
 NSMutableArray *functions=[NSMutableArray array];
 for(id f in descriptor.functions) {
  id ff=NBKFrontEndFunction(self,f,&e);
  if(!ff){NBKLOG(@"kernel-libs: stitched library refused: %@",e.localizedDescription);if(error)*error=e;return nil;}
  [functions addObject:ff];
 }
 copy.functions=functions;
 if(SEL archives=NSSelectorFromString(@"setBinaryArchives:");[copy respondsToSelector:archives])   // ours hold nothing the front end could use
  ((void(*)(id,SEL,id))objc_msgSend)(copy,archives,@[]);
 id made=((NBKNew2)method_getImplementation(baseMethod))(self,_cmd,copy,&e);   // the graph -> one AIR module, in the front end
 if(!made){NBKLOG(@"kernel-libs: stitched library refused by the front end: %@",e.localizedDescription);if(error)*error=e;return nil;}
 id library=NBKAdopt(self,made,&e);
 NBKLOG(@"kernel-libs: stitched library of %lu functions, %lu graphs -> %@ functions %@%@",(unsigned long)functions.count,
        (unsigned long)descriptor.functionGraphs.count,library?@"ours":@"REFUSED",[[made functionNames] componentsJoinedByString:@" "],
        library?@"":[@": " stringByAppendingString:e.localizedDescription?:@"?"]);
 if(error)*error=library?nil:e;
 return library;
}
static void nbk_newStitchedLibraryAsync(id self,SEL _cmd,MTLStitchedLibraryDescriptor *descriptor,void (^handler)(id<MTLLibrary>,NSError *)) {
 handler=[handler copy];
 MTLStitchedLibraryDescriptor *copy=[descriptor copy];
 const bool spi=sel_isEqual(_cmd,NSSelectorFromString(@"newLibraryWithDescriptor:completionHandler:"));
 SEL sync=spi?NSSelectorFromString(@"newLibraryWithDescriptor:error:"):@selector(newLibraryWithStitchedDescriptor:error:);
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
  NSError *e=nil;
  id library=nbk_newStitchedLibrary(self,sync,copy,&e);
  if(handler)handler(library,e);
 });
}

// ---- hooks on the library and function classes
static IMP gNBKOrigNewFunction,gNBKOrigMakeFunction;
static void NBKNote(id library,id function,NSString *name) {
 NBKSource *source=NBKSourceOf(library);
 if(!function || !source)return;
 NBKFunctionInfo *info=[NBKFunctionInfo new];info.source=source;info.name=name;
 objc_setAssociatedObject(function,&gNBKInfoKey,info,OBJC_ASSOCIATION_RETAIN);
}
static id nbk_newFunctionWithName(id self,SEL _cmd,NSString *name) __attribute__((ns_returns_retained));
static id nbk_newFunctionWithName(id self,SEL _cmd,NSString *name) {
 id f=((NBKNew1)gNBKOrigNewFunction)(self,_cmd,name);
 NBKNote(self,f,name);
 return f;
}
static id nbk_makeFunction(id self,SEL _cmd,NSString *name,NSString *specialized,NSUInteger options,id values,NSError **error) __attribute__((ns_returns_retained));
static id nbk_makeFunction(id self,SEL _cmd,NSString *name,NSString *specialized,NSUInteger options,id values,NSError **error) {
 id f=((NBKMake5)gNBKOrigMakeFunction)(self,_cmd,name,specialized,options,values,error);
 NBKNote(self,f,name);
 return f;
}
static id nbk_returnType(id self,SEL _cmd) {NBKFunctionInfo *info=NBKInfoOf(self);[info look];return info.returnType;}
static id nbk_arguments(id self,SEL _cmd) {NBKFunctionInfo *info=NBKInfoOf(self);[info look];return info.arguments;}

// Whether the switch's value names this process. The value is a list as in /var/local/mtl2-clients (mtl2_clients.h): names,
// shell patterns, -PATTERN to exclude; "*" is every process. No value, or one that does not name the process: no.
static bool NBKListed(const char *value,const char *process) {
 if(!value || !process)return false;
 char text[MTL2_CLIENTS_MAX+1];
 strlcpy(text,value,sizeof text);
 return mtl2_clients_match(text,process)!=0;
}

// Installs all of the above. deviceClass: the frontend's device class (a subclass of _MTLDevice); libraryClass and functionClass:
// its library and function classes. Once per process.
static bool NBKInstall(Class deviceClass,Class libraryClass,Class functionClass,NBKLogger logger) {
 static bool done;
 if(done)return true;
 gNBKLog=logger;gNBKDeviceClass=deviceClass;gNBKBase=objc_getClass("_MTLDevice");
 if(!gNBKBase || !deviceClass || !libraryClass || !functionClass){NBKLOG(@"kernel-libs: not installed (a class is missing)");return false;}
 auto swap=[](Class c,SEL sel,IMP imp)->IMP {
  Method m=class_getInstanceMethod(c,sel);
  if(!m)return nullptr;
  IMP old=method_getImplementation(m);
  class_replaceMethod(c,sel,imp,method_getTypeEncoding(m));   // adds it to c when c only inherited it
  return old;
 };
 gNBKOrigData=swap(deviceClass,@selector(newLibraryWithData:error:),(IMP)nbk_newLibraryWithData);
 gNBKOrigFile=swap(deviceClass,@selector(newLibraryWithFile:error:),(IMP)nbk_newLibraryWithFile);
 gNBKOrigNewFunction=swap(libraryClass,@selector(newFunctionWithName:),(IMP)nbk_newFunctionWithName);
 gNBKOrigMakeFunction=swap(libraryClass,NSSelectorFromString(@"makeFunctionWithName:specializedName:options:constantValues:error:"),(IMP)nbk_makeFunction);
 if(!gNBKOrigData || !gNBKOrigFile || !gNBKOrigNewFunction){NBKLOG(@"kernel-libs: not installed (a method of the frontend is missing)");return false;}
 swap(deviceClass,@selector(newLibraryWithSource:options:error:),(IMP)nbk_newLibraryWithSource);
 swap(deviceClass,@selector(newLibraryWithSource:options:completionHandler:),(IMP)nbk_newLibraryWithSourceAsync);
 for(NSString *name in @[@"newLibraryWithStitchedDescriptor:error:",@"newLibraryWithDescriptor:error:"]) {
  SEL sel=NSSelectorFromString(name);
  if(!swap(deviceClass,sel,(IMP)nbk_newStitchedLibrary))class_addMethod(deviceClass,sel,(IMP)nbk_newStitchedLibrary,"@@:@^@");
 }
 for(NSString *name in @[@"newLibraryWithStitchedDescriptor:completionHandler:",@"newLibraryWithDescriptor:completionHandler:"]) {
  SEL sel=NSSelectorFromString(name);
  if(!swap(deviceClass,sel,(IMP)nbk_newStitchedLibraryAsync))class_addMethod(deviceClass,sel,(IMP)nbk_newStitchedLibraryAsync,"v@:@@?");
 }
 class_replaceMethod(functionClass,@selector(returnType),(IMP)nbk_returnType,"@@:");
 class_replaceMethod(functionClass,@selector(arguments),(IMP)nbk_arguments,"@@:");
 done=true;
 NBKLOG(@"kernel-libs: installed (source and stitched libraries through the language front end, reflection from the AIR)");
 return true;
}
