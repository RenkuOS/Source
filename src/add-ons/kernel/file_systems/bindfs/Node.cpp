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
	fSourceVnode(NULL),
	fSourceNode(NULL)
{
}


Node::~Node()
{
	if (fSourceVnode != NULL)
		vfs_put_vnode(fSourceVnode);
}


void
Node::SetSourceVnode(struct vnode* sourceVnode)
{
	fSourceVnode = sourceVnode;
	fSourceNode = sourceVnode != NULL
		? vfs_fsnode_for_vnode(sourceVnode) : NULL;
}
