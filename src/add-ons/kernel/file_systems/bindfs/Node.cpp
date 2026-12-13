/*
 * Copyright 2011, Oliver Tappe <zooey@hirschkaefer.de>
 * Distributed under the terms of the MIT License.
 */


#include "Node.h"

#include <vfs.h>


Node::Node(ino_t id, mode_t mode)
	:
	fSourceID(id),
	fMode(mode),
	fSourceVnodeUsers(0),
	fSourceVnode(NULL)
{
	mutex_init(&fLock, "bindfs node");
}


Node::~Node()
{
	if (fSourceVnode != NULL)
		vfs_put_vnode(fSourceVnode);

	mutex_destroy(&fLock);
}


/*!	Keeps the source vnode referenced until the matching
	ReleaseSourceVnode() call. This is used for source cookies (open files,
	directories, and attributes), which must not outlive the source vnode.
	The node cache itself does not hold a reference, so deleted source files
	can be reclaimed while the bindfs mount exists.
*/
void
Node::AcquireSourceVnode(struct vnode* sourceVnode)
{
	mutex_lock(&fLock);

	if (fSourceVnodeUsers++ == 0) {
		// The caller holds a reference, so it is safe to acquire another one.
		vfs_acquire_vnode(sourceVnode);
		fSourceVnode = sourceVnode;
	}

	mutex_unlock(&fLock);
}


void
Node::ReleaseSourceVnode()
{
	struct vnode* sourceVnode = NULL;

	mutex_lock(&fLock);

	if (fSourceVnodeUsers == 0) {
		mutex_unlock(&fLock);
		return;
	}

	if (--fSourceVnodeUsers == 0) {
		sourceVnode = fSourceVnode;
		fSourceVnode = NULL;
	}

	mutex_unlock(&fLock);

	if (sourceVnode != NULL)
		vfs_put_vnode(sourceVnode);
}
