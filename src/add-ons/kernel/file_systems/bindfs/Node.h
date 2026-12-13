/*
 * Copyright 2011, Oliver Tappe <zooey@hirschkaefer.de>
 * Distributed under the terms of the MIT License.
 */
#ifndef NODE_H
#define NODE_H


#include <fs_interface.h>


struct vnode;


class Node {
public:
								Node(ino_t sourceID, mode_t mode);
								~Node();

			ino_t				ID() const			{ return fSourceID; }
									// currently, we reuse the source-ID

			ino_t				SourceID() const	{ return fSourceID; }
			mode_t				Mode() const		{ return fMode; }

			void				SetSourceVnode(struct vnode* sourceVnode);
			struct vnode*		SourceVnode() const	{ return fSourceVnode; }
			fs_vnode*			SourceNode() const	{ return fSourceNode; }

protected:
			ino_t				fSourceID;
			mode_t				fMode;
			struct vnode*		fSourceVnode;
			fs_vnode*			fSourceNode;
};


#endif	// NODE_H
